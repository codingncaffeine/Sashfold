#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::note_picture_origin(PictureOrigins& origins, net::Url const& requested, net::FetchResponse const& response)
{
    PictureOrigin origin;
    origin.from = response.final_url;
    if (std::string const* const allow = net::find_header(response.headers, "access-control-allow-origin"))
        origin.allow_origin = *allow;
    if (std::string const* const credentials = net::find_header(response.headers, "access-control-allow-credentials"))
        origin.allow_credentials = *credentials == "true";
    origins[requested.serialize(true)] = std::move(origin);
}

bool Browser::Impl::plane_at(PlaneMotion const& motion, double now_ms, std::array<double, 9>& to_page, float& opacity)
{
    std::size_t const count = motion.to_page.size();
    if (count == 0 || count != motion.opacity.size() || !(motion.step_ms > 0))
        return false;
    double at = (now_ms - motion.first_ms) / motion.step_ms;
    if (!std::isfinite(at))
        return false;
    auto const whole = static_cast<double>(count);
    if (motion.repeats) {
        at = std::fmod(at, whole);
        if (at < 0)
            at += whole;
    } else {
        at = std::clamp(at, 0.0, whole - 1);
    }
    std::size_t const first = std::min(count - 1, static_cast<std::size_t>(std::floor(at)));
    std::size_t const second = motion.repeats ? (first + 1) % count : std::min(count - 1, first + 1);
    double const weight = std::clamp(at - std::floor(at), 0.0, 1.0);
    for (std::size_t i = 0; i < 9; ++i)
        to_page[i] = motion.to_page[first][i] + (motion.to_page[second][i] - motion.to_page[first][i]) * weight;
    opacity = motion.opacity[first] + (motion.opacity[second] - motion.opacity[first]) * static_cast<float>(weight);
    return true;
}

std::array<double, 9> Browser::Impl::planes_joined(std::array<double, 9> const& outer, std::array<double, 9> const& inner)
{
    std::array<double, 9> out {};
    for (std::size_t row = 0; row < 3; ++row)
        for (std::size_t column = 0; column < 3; ++column)
            out[row * 3 + column] = outer[row * 3] * inner[column] + outer[row * 3 + 1] * inner[3 + column] + outer[row * 3 + 2] * inner[6 + column];
    return out;
}

void Browser::Impl::put_together(Bitmap& whole, ScrollPicture const& parts)
{
    for (auto const& [top, band] : parts.bands) {
        int const y = top - parts.scroll_y;
        if (y < whole.height() && y + band.height() > 0)
            whole.blit(*band.pixels(), 0, y);
    }
    for (ShownScroller const& shown : parts.scrollers) {
        Rect const through = shown.clip.value_or(shown.port);
        whole.set_clip(Rect { through.x, through.y - parts.scroll_y, through.width, through.height });
        for (auto const& [top, band] : shown.bands)
            whole.draw(*band, shown.content_x, shown.port.y - shown.offset_y + top - parts.scroll_y);
        draw_bar(whole, shown, 0, -parts.scroll_y, shown.offset_y);
    }
    for (ShownPlane const& shown : parts.planes) {
        std::array<double, 9> to_page {};
        float opacity = 1;
        if (!shown.picture || !shown.motion || !plane_at(*shown.motion, parts.frame_ms, to_page, opacity))
            continue;
        whole.set_clip(shown.clip ? std::optional<Rect>(Rect { shown.clip->x, shown.clip->y - parts.scroll_y, shown.clip->width, shown.clip->height }) : std::nullopt);
        whole.draw_transformed(*shown.picture,
            planes_joined(plane_moved(0, -static_cast<double>(parts.scroll_y)), planes_joined(to_page, plane_moved(shown.offset_x, shown.offset_y))), opacity);
    }
    whole.set_clip(std::nullopt);
    if (parts.over)
        whole.draw(*parts.over, parts.over_rect.x, parts.over_rect.y);
    if (parts.fixed)
        whole.draw(*parts.fixed, 0, 0);
    if (parts.thumb)
        whole.draw(*parts.thumb, parts.thumb_rect.x, parts.thumb_rect.y);
}

void Browser::Impl::say_bar(ShownScroller& shown, KeptScroller& kept, layout::Fragment const& box)
{
    auto const across = static_cast<float>(shown.offset_x);
    layout::ScrollOffset const now { across, static_cast<float>(shown.offset_y) };
    // The bar across the foot, which stands where the page has it.
    if (std::optional<paint::ScrollbarGeometry> const foot = paint::horizontal_scrollbar(box, now); foot && !foot->thumb.is_empty()) {
        if (!kept.thumb_across || kept.thumb_across->width() != foot->thumb.width || kept.thumb_across->height() != foot->thumb.height)
            kept.thumb_across = paint::bar_thumb_picture(foot->thumb.width, foot->thumb.height);
        shown.track_across = foot->track;
        shown.thumb_across = kept.thumb_across;
        shown.thumb_across_at = foot->thumb;
    }
    std::optional<paint::ScrollbarGeometry> const bar = paint::vertical_scrollbar(box, now);
    std::optional<paint::ScrollbarGeometry> const first = paint::vertical_scrollbar(box, layout::ScrollOffset { across, 0 });
    std::optional<paint::ScrollbarGeometry> const last = paint::vertical_scrollbar(box, layout::ScrollOffset { across, static_cast<float>(shown.max_y) });
    if (!bar || !first || !last || bar->thumb.is_empty())
        return;
    if (!kept.thumb || kept.thumb->width() != bar->thumb.width || kept.thumb->height() != bar->thumb.height)
        kept.thumb = paint::bar_thumb_picture(bar->thumb.width, bar->thumb.height);
    shown.track = bar->track;
    shown.thumb = kept.thumb;
    shown.thumb_now = bar->thumb;
    shown.thumb_first_y = first->thumb.y;
    shown.thumb_last_y = last->thumb.y;
}

void Browser::Impl::draw_bar(Bitmap& onto, ShownScroller const& shown, int x, int y, int at)
{
    if (!shown.track.is_empty() && shown.thumb) {
        onto.fill_rect(Rect { shown.track.x + x, shown.track.y + y, shown.track.width, shown.track.height }, paint::bar_track_color());
        onto.draw(*shown.thumb, shown.thumb_now.x + x, shown.thumb_y(at) + y);
    }
    if (!shown.track_across.is_empty() && shown.thumb_across) {
        onto.fill_rect(Rect { shown.track_across.x + x, shown.track_across.y + y, shown.track_across.width, shown.track_across.height },
            paint::bar_track_color());
        onto.draw(*shown.thumb_across, shown.thumb_across_at.x + x, shown.thumb_across_at.y + y);
    }
}

std::unique_ptr<BuiltinChooser> Browser::Impl::make_builtin_chooser(platform::FileChoice choice)
{
    {
        std::lock_guard const lock(wake_sink->mutex);
        wake_sink->wake = wake_window;
    }
    std::string start = builtin_chooser_folder;
    auto made = std::make_unique<BuiltinChooser>(std::move(choice), std::move(start), [sink = wake_sink] {
        std::lock_guard const lock(sink->mutex);
        if (sink->wake)
            sink->wake();
    });
    builtin_chooser = made.get();
    dirty.mark();
    return made;
}

ChooserLook Browser::Impl::chooser_look() const
{
    Theme const& t = theme;
    ChooserLook look;
    look.background = t.popup_background;
    look.border = t.popup_border;
    look.text = t.popup_text;
    look.muted = t.popup_text_muted;
    look.disabled = t.popup_disabled_text;
    look.highlight = t.popup_highlight;
    look.highlight_text = t.popup_highlight_text;
    look.accent = t.accent;
    look.field_background = t.address_background;
    look.font_size = t.font_size / std::max(0.5f, scale);
    look.scale = scale;
    return look;
}

bool Browser::Impl::front_key_sheet()
{
    Tab const* const front = engine_self ? nullptr : active_tab();
    std::optional<KeySheetState> const state = front ? security_keys->state_for(key_owner(*front)) : std::nullopt;
    if (!state)
        return false;
    key_sheet.update(*state);
    key_sheet.layout(layout_chrome().content, layout_chrome().address.x, key_sheet_look());
    return true;
}

void Browser::Impl::ask_for_sign_ins(bool waits)
{
    loader.set_sign_in_ask([store = dialogs, waits, window = std::this_thread::get_id()](Loader::SignInAsked const& asked) -> std::optional<net::Credentials> {
        PageDialog dialog;
        dialog.kind = PageDialog::Kind::SignIn;
        dialog.site = asked.site;
        dialog.message = asked.realm;
        dialog.text = asked.username;
        dialog.refused = asked.refused;
        dialog.in_the_clear = asked.in_the_clear;
        dialog.proxy = asked.proxy;
        std::optional<PageDialogAnswer> given = store->planned(dialog);
        if (!given && waits && std::this_thread::get_id() != window)
            given = store->ask(nullptr, dialog, asked.ended, asked.tab);
        else if (!given)
            store->note(dialog);
        if (!given || !given->accepted)
            return std::nullopt;
        return net::Credentials { std::move(given->text), std::move(given->password) };
    });
}

bool Browser::Impl::front_dialog()
{
    Tab const* const front = engine_self ? nullptr : active_tab();
    std::optional<PageDialogs::Open> const open = front ? dialogs->open_for(key_owner(*front), question_tab(*front)) : std::nullopt;
    if (!open)
        return false;
    dialog_sheet.update(*open);
    dialog_sheet.layout(layout_chrome().content, layout_chrome().address.x, key_sheet_look());
    return true;
}

void Browser::Impl::act_on_dialog(DialogSheetAction const& action)
{
    switch (action.kind) {
    case DialogSheetAction::Kind::None: break;
    case DialogSheetAction::Kind::Answer: dialogs->answer(dialog_sheet.id(), action.answer); break;
    case DialogSheetAction::Kind::Copy: write_clipboard(action.text); break;
    case DialogSheetAction::Kind::Paste:
        if (std::optional<std::string> const text = read_clipboard())
            dialog_sheet.insert(decode_utf8(*text));
        break;
    }
    dirty.mark();
}

void Browser::Impl::hear_dialogs()
{
    if (std::uint64_t const now = dialogs->generation(); now != dialogs_seen) {
        dialogs_seen = now;
        dirty.mark();
    }
}

bindings::HostHooks::DialogAnswer Browser::Impl::ask_reader(Tab& tab, net::Url const& url, bindings::HostHooks::DialogKind kind,
    std::string const& message, std::string const& text)
{
    using Kind = bindings::HostHooks::DialogKind;
    bool const on_the_way_out = kind == Kind::Leave || kind == Kind::Reload;
    if (tab.side || (!on_the_way_out && tab.dialogs_silenced))
        return {};
    PageDialog asked;
    asked.kind = kind == Kind::Alert ? PageDialog::Kind::Alert
        : kind == Kind::Confirm      ? PageDialog::Kind::Confirm
        : kind == Kind::Prompt       ? PageDialog::Kind::Prompt
        : kind == Kind::Leave        ? PageDialog::Kind::Leave
                                     : PageDialog::Kind::Reload;
    if (is_web_scheme(url.scheme) && !url.host.empty())
        asked.site = url.serialize_origin().substr(url.scheme.size() + 3);
    asked.message = message;
    asked.text = text;
    asked.may_silence = !on_the_way_out && tab.dialogs_asked > 0;
    if (!on_the_way_out)
        ++tab.dialogs_asked;
    std::shared_ptr<PageDialogs> const store = engine_self ? engine_self->shell->dialogs : dialogs;
    std::optional<PageDialogAnswer> given = store->planned(asked);
    if (!given && engine_self && engine_self->threaded) {
        // Its turn is given up while it waits, for the shell reads the
        // page in place between turns (FrontPage), and this one may
        // last as long as the reader likes: nothing here moves until
        // the answer has come and the turn is its own again.
        engine_self->turn.unlock();
        given = store->ask(engine_self, std::move(asked), [engine = engine_self] {
            return engine->stopping.load(std::memory_order_relaxed) || engine->interrupt.load(std::memory_order_relaxed);
        });
        engine_self->turn.lock();
    } else if (!given) {
        store->note(asked);
        tab.console.push_back("info: " + PageDialogs::described(asked) + " (dismissed)");
    }
    if (!given)
        return {};
    if (given->silence)
        tab.dialogs_silenced = true;
    return { given->accepted, std::move(given->text) };
}

KeySheetLook Browser::Impl::key_sheet_look() const
{
    ChooserLook const popup = chooser_look();
    KeySheetLook look;
    look.background = popup.background;
    look.border = popup.border;
    look.text = popup.text;
    look.muted = popup.muted;
    look.highlight = popup.highlight;
    look.highlight_text = popup.highlight_text;
    look.accent = popup.accent;
    look.field_background = popup.field_background;
    look.danger = theme.insecure_indicator;
    look.font_size = popup.font_size;
    look.scale = popup.scale;
    return look;
}

void Browser::Impl::act_on_key_sheet(KeySheetAction const& action)
{
    std::uint64_t const id = key_sheet.id();
    switch (action.kind) {
    case KeySheetAction::Kind::None: break;
    case KeySheetAction::Kind::Cancel: security_keys->dismiss(id); break;
    case KeySheetAction::Kind::Pin: security_keys->answer_pin(id, action.pin); break;
    case KeySheetAction::Kind::Account: security_keys->choose_account(id, action.account); break;
    case KeySheetAction::Kind::Consent: security_keys->consent(id, action.allow); break;
    }
    dirty.mark();
}

bool Browser::Impl::hear_security_keys()
{
    bool settings = false;
    if (key_settings.shown() && security_keys->active() > 0) {
        key_settings.close();
        settings = true;
    }
    settings = key_settings.hear() || settings;
    if (settings)
        dirty.mark();
    std::uint64_t const now = security_keys->generation();
    if (now == key_sheet_seen)
        return settings;
    key_sheet_seen = now;
    dirty.mark();
    return true;
}

bool Browser::Impl::key_settings_up()
{
    if (engine_self || !key_settings.shown())
        return false;
    ChromeLayout const c = layout_chrome();
    key_settings.layout(c.content, c.menu_button.right(), key_sheet_look());
    return true;
}

bindings::MouseInit Browser::Impl::drag_point(Tab const& tab, int x, int y) const
{
    bindings::MouseInit init;
    init.client_x = pressed_client.first + static_cast<int>(std::lround(to_css_px(tab, static_cast<float>(x - pressed_at_x))));
    init.client_y = pressed_client.second + static_cast<int>(std::lround(to_css_px(tab, static_cast<float>(y - pressed_at_y))));
    return init;
}

std::int64_t Browser::Impl::unix_now() const
{
    if (unix_clock)
        return unix_clock();
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void Browser::Impl::note_frame_painted(std::optional<Rect> part)
{
    ++frame_version;
    if (!part || frame_changed_whole) {
        frame_changed_whole = true;
        return;
    }
    if (frame_changed.is_empty()) {
        frame_changed = *part;
        return;
    }
    int const x0 = std::min(frame_changed.x, part->x);
    int const y0 = std::min(frame_changed.y, part->y);
    int const x1 = std::max(frame_changed.right(), part->right());
    int const y1 = std::max(frame_changed.bottom(), part->bottom());
    frame_changed = Rect { x0, y0, x1 - x0, y1 - y0 };
}

void Browser::Impl::press_in_address(int x, bool extend)
{
    double const now = script_now();
    bool const again = now - address_pressed_at < 500 && std::abs(x - address_pressed_x) <= 4;
    address_presses = again ? address_presses + 1 : 1;
    address_pressed_at = now;
    address_pressed_x = x;
    std::size_t const at = address_place_at(x);
    if (address_presses == 2) {
        std::u32string const text = decode_utf8(address);
        std::size_t const index = decode_utf8(std::string_view(address).substr(0, at)).size();
        auto const [first, last] = field_edit::word_at(text, index);
        address_anchor = utf8_of(text.substr(0, first)).size();
        caret = utf8_of(text.substr(0, last)).size();
    } else if (address_presses >= 3) {
        address_select_all();
    } else {
        address_move(at, extend);
        address_dragging = true;
    }
    dirty.mark();
}

void Browser::Impl::question_key(platform::KeyEvent const& key)
{
    using platform::Key;
    int const at = question_focus.value_or(0);
    bool const back = key.key == Key::Left || (key.key == Key::Tab && key.shift);
    bool const on = key.key == Key::Right || (key.key == Key::Tab && !key.shift);
    if (back || on) {
        question_focus = (at + (back ? 2 : 1)) % 3;
        dirty.mark();
    } else if (key.key == Key::Enter || key.key == Key::Space || key.key == Key::Escape) {
        question_focus.reset();
        if (key.key == Key::Escape || at == 2)
            answer_question(std::nullopt);
        else
            answer_question(at == 0);
    }
}

bool Browser::Impl::question_takes(platform::KeyEvent const& key)
{
    using platform::Key;
    if (!question_showing()) {
        question_focus.reset();
        return false;
    }
    if (key.alt && key.shift && !key.ctrl && key.key == Key::Letter && key.letter == U'A') {
        question_focus = 0;
        address_focus = false;
        find_focus = false;
        dirty.mark();
        return true;
    }
    if (!question_focus || key.ctrl)
        return false;
    question_key(key);
    return true;
}

bool Browser::Impl::question_showing() const
{
    Tab const* const front = active < tabs.size() ? &tabs[active] : nullptr;
    return front && (!access_asks.empty() || capture_question(*front) || notification_question(*front));
}

std::string Browser::Impl::question_identity() const
{
    if (!access_asks.empty())
        return "access " + access_asks.front().extension + " " + std::to_string(access_asks.front().asked.time_since_epoch().count());
    if (active >= tabs.size())
        return {};
    if (CaptureQuestion const* const asked = capture_question(tabs[active]))
        return "page " + std::to_string(asked->number);
    return notification_question(tabs[active]) ? "page " + std::to_string(tabs[active].permission_ask_number) : std::string();
}

void Browser::Impl::note_question()
{
    std::string now = question_identity();
    if (now == question_up)
        return;
    question_up = std::move(now);
    question_up_since = std::chrono::steady_clock::now();
}

std::chrono::milliseconds Browser::Impl::question_wait()
{
    note_question(); // (one that was never drawn has only come up now)
    auto const up = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - question_up_since);
    return std::max(std::chrono::milliseconds(0), question_too_soon - up);
}

bool Browser::Impl::asked_too_often(std::string const& site, std::string const& what) const
{
    auto const found = questions_closed.find({ site, what });
    return found != questions_closed.end() && found->second >= most_closed;
}

void Browser::Impl::answer_question(std::optional<bool> answer)
{
    if (!access_asks.empty())
        answer_access_ask(answer.value_or(false));
    else if (active < tabs.size() && capture_question(tabs[active]))
        answer_capture_question(active, answer);
    else
        answer_notification_question(active, answer);
}

std::vector<std::u32string> Browser::Impl::access_lines() const
{
    std::vector<std::u32string> out;
    if (access_asks.empty())
        return out;
    float const room = static_cast<float>(std::max(60, width - 4 * theme.padding));
    for (std::string const& line : access_asks.front().lines) {
        std::u32string const text = U"\u2022 " + decode_utf8(line);
        std::u32string row;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t const space = std::min(text.find(U' ', at), text.size());
            std::u32string const word = text.substr(at, space - at);
            std::u32string const longer = row.empty() ? word : row + U" " + word;
            if (row.size() > 2 && text_width(longer, theme.font_size) > room) {
                out.push_back(std::move(row));
                row = U"   " + word;
            } else {
                row = longer;
            }
            at = space + 1;
        }
        out.push_back(std::move(row));
    }
    return out;
}

void Browser::Impl::focus_address(bool select_everything)
{
    question_focus.reset();
    find_focus = false;
    chrome_focus.reset();
    address_focus = true;
    address_typing = false;
    caret = address.size();
    address_anchor = select_everything ? 0 : caret;
    dirty.mark();
}

void Browser::Impl::blur_address()
{
    if (!address_focus)
        return;
    address_focus = false;
    address_anchor = caret;
    address_dragging = false;
    leave_keyword();
    close_suggestions();
    dirty.mark();
}

std::string Browser::Impl::site_shown(std::string const& site)
{
    if (site == "file://")
        return "A file on this computer";
    std::size_t const scheme_end = site.find("://");
    return scheme_end == std::string::npos ? site : site.substr(scheme_end + 3);
}

std::string Browser::Impl::notification_state(std::string const& site) const
{
    if (!notifications_available)
        return "denied";
    auto const found = notification_sites.find(site);
    if (found == notification_sites.end())
        return "default";
    return found->second ? "granted" : "denied";
}

// --- Cameras and microphones ---

std::string Browser::Impl::capture_words(bindings::CaptureAsk const& ask, bool briefly)
{
    std::string const what = ask.display ? "screen" : ask.camera && ask.microphone ? "camera and microphone" : ask.camera ? "camera" : "microphone";
    return briefly ? ": " + what + "?" : (ask.display ? " wants to see your " : " wants to use your ") + what;
}

std::string Browser::Impl::recording_words(bindings::CaptureUse const& use)
{
    std::string words;
    for (auto const& [used, name] : { std::pair { use.camera, "camera" }, std::pair { use.microphone, "microphone" }, std::pair { use.display, "screen" } }) {
        if (used)
            words += (words.empty() ? "Using your " : " and ") + std::string(name);
    }
    return words;
}

Browser::Impl::CaptureQuestion const* Browser::Impl::capture_question(Tab const& tab) const
{
    HistoryEntry const* const entry = tab.current();
    for (CaptureQuestion const& question : tab.capture_questions) {
        if (!question.ask.asker.expired() && entry && entry->final_url.serialize_origin() == question.site)
            return &question;
    }
    return nullptr;
}

std::optional<bool> Browser::Impl::capture_answer_known(CaptureQuestion const& question) const
{
    if (question.ask.display)
        return std::nullopt;
    bool all = true;
    for (auto const& [asked, name] : { std::pair { question.ask.camera, "camera" }, std::pair { question.ask.microphone, "microphone" } }) {
        if (!asked)
            continue;
        SiteRules::Answer const said = site_rules->answer(name, question.site);
        if (said == SiteRules::Answer::Block)
            return false;
        all = all && said == SiteRules::Answer::Allow;
    }
    return all ? std::optional(true) : std::nullopt;
}

void Browser::Impl::ask_about_capture(dom::Document const* document, CaptureQuestion question)
{
    if (engine_self) {
        ask_shell([question = std::move(question)](Impl& shell, std::size_t tab) { shell.show_capture_question(tab, question); });
        return;
    }
    if (Tab const* const owner = tab_of(document))
        show_capture_question(index_of(*owner), std::move(question));
}

void Browser::Impl::show_capture_question(std::size_t tab, CaptureQuestion question)
{
    if (tab >= tabs.size())
        return;
    // Answered since the page read it, in another tab of the site's.
    if (std::optional<bool> const known = capture_answer_known(question))
        return question.done(known);
    if ((question.ask.camera && asked_too_often(question.site, "camera")) || (question.ask.microphone && asked_too_often(question.site, "microphone"))
        || (question.ask.display && asked_too_often(question.site, "screen")))
        return question.done(std::nullopt);
    question.number = ++questions_put;
    std::vector<CaptureQuestion>& questions = tabs[tab].capture_questions;
    std::erase_if(questions, [](CaptureQuestion const& one) { return one.ask.asker.expired(); });
    questions.push_back(std::move(question));
    dirty.mark();
}

void Browser::Impl::answer_capture_question(std::size_t tab, std::optional<bool> allowed)
{
    CaptureQuestion const* const shown = tab < tabs.size() ? capture_question(tabs[tab]) : nullptr;
    if (!shown)
        return;
    std::vector<CaptureQuestion>& questions = tabs[tab].capture_questions;
    auto const at = questions.begin() + (shown - questions.data());
    CaptureQuestion const question = std::move(*at);
    questions.erase(at);
    dirty.mark();
    for (auto const& [asked, name] : { std::pair { question.ask.camera, "camera" }, std::pair { question.ask.microphone, "microphone" }, std::pair { question.ask.display, "screen" } }) {
        if (asked && !allowed)
            ++questions_closed[{ question.site, name }];
        else if (asked)
            questions_closed.erase({ question.site, name });
    }
    if (allowed && question.kept && !question.ask.display) {
        SiteRules::Answer const answer = *allowed ? SiteRules::Answer::Allow : SiteRules::Answer::Block;
        if (question.ask.camera)
            site_rules->set_answer("camera", question.site, answer);
        if (question.ask.microphone)
            site_rules->set_answer("microphone", question.site, answer);
    }
    question.done(allowed);
    capture_rules_changed();
}

void Browser::Impl::capture_rules_changed()
{
    if (engine_self) {
        ask_shell([](Impl& shell, std::size_t) { shell.capture_rules_changed(); });
        return;
    }
    for (Tab& tab : tabs) {
        std::erase_if(tab.capture_questions, [this](CaptureQuestion const& question) {
            std::optional<bool> const known = capture_answer_known(question);
            if (known)
                question.done(known);
            return known.has_value();
        });
        if (!tab.engine && tab.realm)
            tab.realm->permissions_changed();
    }
    tell_pages([](Browser& page) {
        for (Tab const& tab : page.m_impl->tabs) {
            if (tab.realm)
                tab.realm->permissions_changed();
        }
    });
    dirty.mark();
}

void Browser::Impl::hear_capture()
{
    if (engine_self || !capture_moved->exchange(false))
        return;
    for (Tab const& tab : tabs) {
        if (!tab.engine && tab.realm)
            tab.realm->capture_devices_changed();
    }
    tell_pages([](Browser& page) {
        for (Tab const& tab : page.m_impl->tabs) {
            if (tab.realm)
                tab.realm->capture_devices_changed();
        }
    });
}

void Browser::Impl::stop_recording(Tab& tab)
{
    if (engine_of(tab)) {
        ask(tab, [](Browser& page) {
            if (!page.m_impl->tabs.empty() && page.m_impl->tabs.front().realm)
                page.m_impl->tabs.front().realm->stop_capture();
        });
    } else if (tab.realm) {
        tab.realm->stop_capture();
    }
}

std::string const* Browser::Impl::notification_question(Tab const& tab) const
{
    if (tab.permission_ask.empty())
        return nullptr;
    HistoryEntry const* const entry = tab.current();
    if (!entry || notification_site(entry->final_url) != tab.permission_ask)
        return nullptr;
    return &tab.permission_ask;
}

void Browser::Impl::ask_about_notifications(dom::Document const* document, std::string const& site)
{
    if (engine_self) {
        ask_shell([site](Impl& shell, std::size_t tab) { shell.show_notification_question(tab, site); });
        return;
    }
    if (Tab const* const owner = tab_of(document))
        show_notification_question(index_of(*owner), site);
}

void Browser::Impl::show_notification_question(std::size_t tab, std::string const& site)
{
    if (tab >= tabs.size())
        return;
    // Answered since the page read it — in another tab of the site's —
    // or there is no notifier after all: the page has the answer now.
    if (!notifications_available || notification_sites.contains(site)) {
        answer_page(tabs[tab], site, notification_state(site));
        return;
    }
    if (asked_too_often(site, "notifications")) {
        answer_page(tabs[tab], site, "default");
        return;
    }
    tabs[tab].permission_ask = site;
    tabs[tab].permission_ask_number = ++questions_put;
    dirty.mark();
}

void Browser::Impl::answer_notification_question(std::size_t tab, std::optional<bool> allowed)
{
    if (tab >= tabs.size() || tabs[tab].permission_ask.empty())
        return;
    std::string const site = std::exchange(tabs[tab].permission_ask, {});
    dirty.mark();
    if (!allowed) {
        ++questions_closed[{ site, "notifications" }];
        answer_page(tabs[tab], site, "default");
        return;
    }
    notification_sites[site] = *allowed;
    tell_notification_sites();
    if (on_notification_sites_changed)
        on_notification_sites_changed();
    // Every tab that was asking the same has its answer.
    answer_page(tabs[tab], site, notification_state(site));
    for (Tab& other : tabs) {
        if (other.permission_ask == site) {
            other.permission_ask.clear();
            answer_page(other, site, notification_state(site));
        }
    }
}

void Browser::Impl::set_notification_site(std::string const& site, std::optional<bool> allowed)
{
    questions_closed.erase({ site, "notifications" });
    if (allowed)
        notification_sites[site] = *allowed;
    else
        notification_sites.erase(site);
    tell_notification_sites();
    if (on_notification_sites_changed)
        on_notification_sites_changed();
    if (notifier && !(allowed && *allowed)) {
        for (auto const& [id, shown] : shown_notices) {
            if (shown.site == site)
                notifier->close(id);
        }
    }
    dirty.mark();
}

void Browser::Impl::tell_notification_sites()
{
    tell_pages([sites = notification_sites, available = notifications_available](Browser& page) {
        page.m_impl->notification_sites = sites;
        page.m_impl->notifications_available = available;
    });
}

void Browser::Impl::answer_page(Tab& tab, std::string const& site, std::string const& state)
{
    if (engine_of(tab)) {
        ask(tab, [site, state](Browser& page) {
            if (!page.m_impl->tabs.empty())
                page.m_impl->notification_answered(page.m_impl->tabs.front(), site, state);
        });
        return;
    }
    notification_answered(tab, site, state);
}

void Browser::Impl::notification_answered(Tab& tab, std::string const& site, std::string const& state)
{
    HistoryEntry const* const entry = tab.current();
    if (!tab.realm || !entry || notification_site(entry->final_url) != site)
        return;
    tab.realm->notification_permission_answered(state);
    dirty.mark();
}

std::uint64_t Browser::Impl::show_notice(dom::Document const* document, std::string const& site, bindings::NotificationRequest const& request)
{
    if (notification_state(site) != "granted")
        return 0;
    std::uint64_t const id = ++notice_ids;
    if (engine_self) {
        ask_shell([id, site, request](Impl& shell, std::size_t tab) { shell.show_notice_for(tab, id, site, request); });
        return id;
    }
    Tab const* const owner = tab_of(document);
    if (!owner)
        return 0;
    show_notice_for(index_of(*owner), id, site, request);
    return id;
}

void Browser::Impl::show_notice_for(std::size_t tab, std::uint64_t page_id, std::string const& site, bindings::NotificationRequest const& request)
{
    if (tab >= tabs.size())
        return;
    // The shell's own word on it: the site is allowed, and it is the
    // site this tab is on — a page speaks for no other.
    HistoryEntry const* const entry = tabs[tab].current();
    auto const allowed = notification_sites.find(site);
    if (!notifier || !entry || notification_site(entry->final_url) != site || allowed == notification_sites.end() || !allowed->second) {
        tell_page_of_notice(tabs[tab], page_id, "error");
        return;
    }
    // Its picture first, if it has one: fetched as the page's own would
    // be, on the loader's threads, and decoded there.
    if (!request.icon.empty()) {
        if (std::optional<net::Url> const icon = net::parse_url(request.icon)) {
            auto coming = std::make_shared<PictureComing>();
            net::Url const page_url = entry->final_url;
            auto const done = [coming, wake = wake_window](net::FetchResult const& result) {
                std::shared_ptr<Bitmap const> picture;
                if (result.response && result.response->status == 200 && result.response->body.size() <= max_icon_bytes)
                    picture = notice_picture(result.response->body);
                {
                    std::lock_guard const lock(coming->mutex);
                    coming->picture = std::move(picture);
                    coming->done = true;
                }
                if (wake)
                    wake();
            };
            net::RequestOwnerScope const asking(owner_of(tabs[tab]));
            if (loader.fetch_in_background(*icon, page_url, referrer_for(&page_url, *icon), net::ResourceKind::Image, tabs[tab].container, done)) {
                WaitingNotice waiting;
                waiting.who = notice_owner(tabs[tab], page_id, site, request.tag);
                waiting.request = request;
                waiting.coming = std::move(coming);
                waiting_notices.push_back(std::move(waiting));
                return;
            }
        }
    }
    put_notice_up(tab, page_id, site, request, nullptr);
}

std::shared_ptr<Bitmap const> Browser::Impl::notice_picture(std::vector<std::uint8_t> const& bytes)
{
    std::optional<Bitmap> decoded = decode_image_bytes(bytes, platform::notice_picture_size);
    if (!decoded || decoded->width() <= 0 || decoded->height() <= 0)
        return nullptr;
    int const largest = std::max(decoded->width(), decoded->height());
    if (largest <= platform::notice_picture_size)
        return std::make_shared<Bitmap const>(std::move(*decoded));
    int const width = std::max(1, decoded->width() * platform::notice_picture_size / largest);
    int const height = std::max(1, decoded->height() * platform::notice_picture_size / largest);
    auto smaller = std::make_shared<Bitmap>(width, height, Color::rgba(0, 0, 0, 0));
    smaller->draw_scaled(*decoded, Rect { 0, 0, width, height });
    return smaller;
}

Browser::Impl::ShownNotice Browser::Impl::notice_owner(Tab const& tab, std::uint64_t page_id, std::string const& site, std::string const& tag) const
{
    ShownNotice who;
    who.engine = tab.engine;
    who.document = tab.engine ? nullptr : tab.document.get();
    who.page_id = page_id;
    who.site = site;
    who.tag = tag;
    return who;
}

bool Browser::Impl::show_waiting_notices()
{
    bool shown = false;
    for (auto it = waiting_notices.begin(); it != waiting_notices.end();) {
        std::shared_ptr<Bitmap const> picture;
        {
            std::lock_guard const lock(it->coming->mutex);
            if (!it->coming->done) {
                ++it;
                continue;
            }
            picture = it->coming->picture;
        }
        WaitingNotice const waiting = std::move(*it);
        it = waiting_notices.erase(it);
        if (Tab* const tab = tab_of_notice(waiting.who)) {
            put_notice_up(index_of(*tab), waiting.who.page_id, waiting.who.site, waiting.request, std::move(picture));
            shown = true;
        }
    }
    return shown;
}

void Browser::Impl::put_notice_up(std::size_t tab, std::uint64_t page_id, std::string const& site, bindings::NotificationRequest const& request,
    std::shared_ptr<Bitmap const> picture)
{
    HistoryEntry const* const entry = tab < tabs.size() ? tabs[tab].current() : nullptr;
    auto const allowed = notification_sites.find(site);
    if (!notifier || !entry || notification_site(entry->final_url) != site || allowed == notification_sites.end() || !allowed->second) {
        if (tab < tabs.size())
            tell_page_of_notice(tabs[tab], page_id, "error");
        return;
    }
    // One with the same tag, of the same site, gives way to it.
    std::uint64_t replaces = 0;
    if (!request.tag.empty()) {
        for (auto const& [id, shown] : shown_notices) {
            if (shown.site == site && shown.tag == request.tag)
                replaces = id;
        }
    }
    platform::Notice notice;
    notice.title = request.title;
    notice.body = request.body;
    notice.site = site_shown(site);
    notice.stays = request.require_interaction;
    notice.silent = request.silent;
    notice.picture = std::move(picture);
    std::uint64_t const id = notifier->show(notice, replaces);
    if (replaces != 0) {
        ShownNotice const before = shown_notices[replaces];
        shown_notices.erase(replaces);
        if (Tab* const its = tab_of_notice(before))
            tell_page_of_notice(*its, before.page_id, "close");
    }
    shown_notices[id] = notice_owner(tabs[tab], page_id, site, request.tag);
}

Browser::Impl::Tab* Browser::Impl::tab_of_notice(ShownNotice const& shown)
{
    std::shared_ptr<Engine> const engine = shown.engine.lock();
    for (Tab& tab : tabs) {
        if (engine ? tab.engine == engine : (!tab.engine && shown.document != nullptr && tab.document.get() == shown.document))
            return &tab;
    }
    return nullptr;
}

void Browser::Impl::tell_page_of_notice(Tab& tab, std::uint64_t page_id, std::string const& type, std::string token)
{
    if (engine_of(tab)) {
        ask(tab, [page_id, type, token](Browser& page) {
            if (!page.m_impl->tabs.empty())
                page.m_impl->notice_event(page.m_impl->tabs.front(), page_id, type, token);
        });
        return;
    }
    notice_event(tab, page_id, type, token);
}

void Browser::Impl::notice_event(Tab& tab, std::uint64_t page_id, std::string const& type, std::string const& token)
{
    if (!tab.realm)
        return;
    bool const forward = tab.realm->notification_event(page_id, type) && type == "click";
    dirty.mark();
    if (!forward)
        return;
    if (engine_self)
        ask_shell([token](Impl& shell, std::size_t at) { shell.bring_forward(at, token); });
    else
        bring_forward(index_of(tab), token);
}

void Browser::Impl::bring_forward(std::size_t tab, std::string const& token)
{
    if (tab >= tabs.size())
        return;
    if (&tabs[tab] != active_tab())
        select_tab(tab);
    if (raise_window)
        raise_window(token);
    dirty.mark();
}

void Browser::Impl::close_notice(dom::Document const* document, std::uint64_t page_id)
{
    if (engine_self) {
        ask_shell([page_id](Impl& shell, std::size_t tab) { shell.close_notice_for(tab, page_id); });
        return;
    }
    if (Tab const* const owner = tab_of(document))
        close_notice_for(index_of(*owner), page_id);
}

void Browser::Impl::close_notice_for(std::size_t tab, std::uint64_t page_id)
{
    if (tab >= tabs.size() || !notifier)
        return;
    // Not up yet, its picture still coming: it never goes up.
    for (auto it = waiting_notices.begin(); it != waiting_notices.end(); ++it) {
        if (it->who.page_id == page_id && tab_of_notice(it->who) == &tabs[tab]) {
            waiting_notices.erase(it);
            tell_page_of_notice(tabs[tab], page_id, "close");
            return;
        }
    }
    for (auto const& [id, shown] : shown_notices) {
        if (shown.page_id == page_id && tab_of_notice(shown) == &tabs[tab]) {
            notifier->close(id);
            return;
        }
    }
}

bool Browser::Impl::hear_notifier()
{
    if (engine_self)
        return false;
    bool heard = false;
    bool const available = notifier != nullptr && notifier->available();
    if (available != notifications_available) {
        notifications_available = available;
        tell_notification_sites();
        heard = true;
    }
    for (Tab& tab : tabs) {
        if (!tab.permission_ask.empty() && !notification_question(tab)) {
            tab.permission_ask.clear();
            dirty.mark();
        }
    }
    if (!notifier)
        return heard;
    heard = show_waiting_notices() || heard;
    for (platform::Notifier::Event const& event : notifier->take_events()) {
        auto const found = shown_notices.find(event.id);
        if (found == shown_notices.end())
            continue;
        heard = true;
        ShownNotice const shown = found->second;
        char const* type = "show";
        switch (event.kind) {
        case platform::Notifier::Event::Kind::Shown: type = "show"; break;
        case platform::Notifier::Event::Kind::Clicked: type = "click"; break;
        case platform::Notifier::Event::Kind::Closed: type = "close"; break;
        case platform::Notifier::Event::Kind::Failed: type = "error"; break;
        }
        if (event.kind == platform::Notifier::Event::Kind::Closed || event.kind == platform::Notifier::Event::Kind::Failed)
            shown_notices.erase(found);
        if (!shown.extension.empty()) {
            // An extension's: its background and pages hear which.
            std::string_view const told = event.kind == platform::Notifier::Event::Kind::Clicked ? "onClicked"
                : event.kind == platform::Notifier::Event::Kind::Shown ? "onShown" : "onClosed";
            extensions->bus().post_all(shown.extension,
                "{\"type\":\"event\",\"name\":\"notifications." + std::string(told) + "\",\"args\":[" + ext::json_quoted(shown.name)
                    + (told == "onClosed" ? ",true]}" : "]}"),
                [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
            continue;
        }
        Tab* const tab = tab_of_notice(shown);
        if (!tab)
            continue;
        // Pressed: its page hears first, and then — unless it said no —
        // its tab and the window come forward.
        tell_page_of_notice(*tab, shown.page_id, type, event.activation_token);
    }
    // A notice whose tab is gone has no one to tell: it is taken down.
    // So is an extension's once the extension is off or gone.
    for (auto it = shown_notices.begin(); it != shown_notices.end();) {
        bool gone = false;
        if (!it->second.extension.empty()) {
            std::optional<ext::Installed> const whose = extensions->find(it->second.extension);
            gone = !whose || !whose->enabled;
        } else {
            gone = tab_of_notice(it->second) == nullptr;
        }
        if (gone) {
            notifier->close(it->first);
            it = shown_notices.erase(it);
        } else {
            ++it;
        }
    }
    return heard;
}

}
