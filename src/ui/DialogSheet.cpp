#include "ui/DialogSheet.h"

#include "core/Unicode.h"
#include "ui/ChromeText.h"
#include "ui/FieldEdit.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace sashfold::ui {

namespace {

using Kind = PageDialog::Kind;
using Direction = dom::forms::TextSelection::Direction;

// The most of a message that is laid out: a page can hand over any amount.
constexpr std::size_t most_message = 10000;
constexpr std::size_t most_field = 100000;

}

void DialogSheet::update(PageDialogs::Open const& open)
{
    if (open.id == m_open.id)
        return;
    m_open = open;
    m_fields[0].text = decode_utf8(open.dialog.text);
    m_fields[0].selection = { 0, m_fields[0].text.size(), Direction::Forward };
    m_fields[0].scroll = 0;
    m_fields[1] = {};
    m_silence = false;
    m_dragging = false;
    m_hover.reset();
    m_focus = !has_fields() ? Stop::Accept : signs_in() && !m_fields[0].text.empty() ? Stop::Password : Stop::Field;
}

std::u32string DialogSheet::title() const
{
    switch (m_open.dialog.kind) {
    case Kind::Leave: return U"Leave this page?";
    case Kind::Reload: return U"Reload this page?";
    case Kind::SignIn: return (m_open.dialog.proxy ? std::u32string(U"Sign in to the proxy ") : std::u32string(U"Sign in to ")) + decode_utf8(m_open.dialog.site);
    default: break;
    }
    return m_open.dialog.site.empty() ? std::u32string(U"This page says") : decode_utf8(m_open.dialog.site) + U" says";
}

std::u32string DialogSheet::message() const
{
    // What a page said as it was left is never shown: every browser says
    // its own words there.
    if (m_open.dialog.kind == Kind::Leave || m_open.dialog.kind == Kind::Reload)
        return U"Changes you made may not be saved.";
    std::u32string kept;
    if (signs_in()) {
        // What the server calls the place is its own word, and is shown as
        // that: one line of it, in quotation marks, after the browser's.
        if (m_open.dialog.refused)
            kept = U"That user name or password wasn't accepted.";
        std::u32string realm;
        for (char32_t const c : decode_utf8(std::string_view(m_open.dialog.message).substr(0, 400))) {
            if (c >= 0x20 && c != 0x7F && c != U'"' && realm.size() < 100)
                realm.push_back(c);
        }
        if (!realm.empty())
            kept += (kept.empty() ? U"" : U"\n") + std::u32string(m_open.dialog.proxy ? U"The proxy calls this \"" : U"The site calls this \"") + realm + U"\".";
        if (m_open.dialog.in_the_clear)
            kept += (kept.empty() ? U"" : U"\n") + std::u32string(U"Your password will be sent without encryption.");
        return kept;
    }
    std::u32string text = decode_utf8(std::string_view(m_open.dialog.message).substr(0, most_message));
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == U'\r') {
            if (i + 1 >= text.size() || text[i + 1] != U'\n')
                kept.push_back(U'\n');
        } else if (text[i] == U'\t') {
            kept += U"    ";
        } else if (text[i] == U'\n' || text[i] >= 0x20) {
            kept.push_back(text[i]);
        }
    }
    return kept;
}

std::vector<DialogSheet::Stop> DialogSheet::stops() const
{
    std::vector<Stop> order;
    if (has_fields())
        order.push_back(Stop::Field);
    if (signs_in())
        order.push_back(Stop::Password);
    if (m_open.dialog.may_silence)
        order.push_back(Stop::Silence);
    if (asks_yes_or_no())
        order.push_back(Stop::Cancel);
    order.push_back(Stop::Accept);
    return order;
}

std::u32string DialogSheet::label(Stop stop) const
{
    switch (stop) {
    case Stop::Field: return signs_in() ? U"User name" : message();
    case Stop::Password: return U"Password";
    case Stop::Silence: return U"Don't let this page ask again";
    case Stop::Cancel: return m_open.dialog.kind == Kind::Leave ? U"Stay" : U"Cancel";
    case Stop::Accept:
        return m_open.dialog.kind == Kind::Leave ? U"Leave" : m_open.dialog.kind == Kind::Reload ? U"Reload"
            : signs_in()                                                                                               ? U"Sign in"
                                                                                                                       : U"OK";
    }
    return {};
}

void DialogSheet::layout(Rect const& area, int anchor_x, KeySheetLook const& look)
{
    m_look = look;
    auto const px = [&](float css) { return static_cast<int>(std::lround(css * look.scale)); };
    float const size = look.font_size * look.scale;
    int const pad = px(16);
    int const margin = px(8);
    int const width = std::clamp(area.width - 2 * margin, std::min(px(280), area.width), px(440));
    int const x = std::clamp(anchor_x, area.x + margin, std::max(area.x + margin, area.right() - margin - width));
    int const y = area.y + margin;
    int const inner = width - 2 * pad;
    int const field_height = px(32);
    int const button_height = px(32);
    m_line_height = static_cast<int>(std::lround(size * 1.45f));
    m_title_box = Rect { x + pad, y + pad - px(2), inner, px(20) };
    m_message_y = m_title_box.bottom() + px(8);

    // (A sign-in's two fields have their names over them.)
    int const name_height = signs_in() ? px(20) : 0;
    int const fields_height = !has_fields() ? 0 : (signs_in() ? 2 : 1) * (px(10) + name_height + field_height);
    int const below = fields_height + (m_open.dialog.may_silence ? px(12) + px(20) : 0) + px(18) + button_height + pad;
    int const room = area.bottom() - margin - m_message_y - below;
    std::size_t const most = static_cast<std::size_t>(std::clamp(room / std::max(m_line_height, 1), 1, 20));
    std::u32string const words = message();
    m_lines = words.empty() ? std::vector<std::u32string> {} : chrome_wrap(words, static_cast<float>(inner), size, most);

    int cursor = m_message_y + static_cast<int>(m_lines.size()) * m_line_height;
    m_boxes.clear();
    for (Stop const stop : { Stop::Field, Stop::Password }) {
        if (!has_fields() || (stop == Stop::Password && !signs_in()))
            continue;
        cursor += px(10) + name_height;
        m_boxes.emplace_back(stop, Rect { x + pad, cursor, inner, field_height });
        cursor += field_height;
    }
    if (m_open.dialog.may_silence) {
        cursor += px(12);
        int const words_width = static_cast<int>(std::ceil(chrome_text_width(label(Stop::Silence), size)));
        m_boxes.emplace_back(Stop::Silence, Rect { x + pad, cursor, std::min(inner, px(16) + px(8) + words_width), px(20) });
        cursor += px(20);
    }
    cursor += px(18);
    auto const button_width = [&](Stop stop) { return std::max(px(84), static_cast<int>(chrome_text_width(label(stop), size)) + px(28)); };
    int const accept_width = button_width(Stop::Accept);
    Rect const accept { x + width - pad - accept_width, cursor, accept_width, button_height };
    if (asks_yes_or_no()) {
        int const cancel_width = button_width(Stop::Cancel);
        m_boxes.emplace_back(Stop::Cancel, Rect { accept.x - px(8) - cancel_width, cursor, cancel_width, button_height });
    }
    m_boxes.emplace_back(Stop::Accept, accept);
    m_box = Rect { x, y, width, cursor + button_height + pad - y };
    keep_caret_in_view();
}

std::u32string DialogSheet::shown(Stop stop) const
{
    return stop == Stop::Password ? std::u32string(m_fields[1].text.size(), U'\u2022') : m_fields[0].text;
}

Rect DialogSheet::box_of(Stop stop) const
{
    for (auto const& [one, box] : m_boxes) {
        if (one == stop)
            return box;
    }
    return {};
}

// The field's text moves only as far as its caret needs to be seen.
void DialogSheet::keep_caret_in_view()
{
    if (!is_field(m_focus) || m_boxes.empty())
        return;
    float const size = m_look.font_size * m_look.scale;
    float const room = static_cast<float>(box_of(m_focus).width) - 20 * m_look.scale;
    std::u32string const words = shown(m_focus);
    float const caret = chrome_text_width(std::u32string_view(words).substr(0, field().selection.focus()), size);
    float const whole = chrome_text_width(words, size);
    float& scroll = field().scroll;
    scroll = std::min(scroll, std::max(0.0f, whole - room + 2));
    if (caret - scroll > room - 2)
        scroll = caret - room + 2;
    if (caret < scroll)
        scroll = caret;
}

void DialogSheet::paint(Bitmap& target) const
{
    KeySheetLook const& look = m_look;
    auto const px = [&](float css) { return static_cast<int>(std::lround(css * look.scale)); };
    float const size = look.font_size * look.scale;
    int const radius = px(10);
    int const hair = std::max(1, px(1));
    for (int i = 1; i <= 4; ++i)
        target.fill_round_rect(Rect { m_box.x - i, m_box.y - i + px(2), m_box.width + 2 * i, m_box.height + 2 * i }, radius + i,
            Color::rgba(0, 0, 0, static_cast<std::uint8_t>(0x18 - i * 4)));
    target.fill_round_box(m_box, radius, hair, look.border, look.background);

    chrome_draw_text(target, chrome_ellipsize(title(), static_cast<float>(m_title_box.width), size * 1.08f), static_cast<float>(m_title_box.x),
        chrome_centered_baseline(m_title_box, size * 1.08f), size * 1.08f, look.text, true);
    for (std::size_t i = 0; i < m_lines.size(); ++i) {
        Rect const line { m_title_box.x, m_message_y + static_cast<int>(i) * m_line_height, m_title_box.width, m_line_height };
        chrome_draw_text(target, m_lines[i], static_cast<float>(line.x), chrome_centered_baseline(line, size), size, look.text);
    }

    auto const ring = [&](Rect const& box, int corner) {
        int const gap = px(2);
        target.fill_round_box(Rect { box.x - gap, box.y - gap, box.width + 2 * gap, box.height + 2 * gap }, corner + gap, px(2), look.accent,
            Color::rgba(0, 0, 0, 0));
    };
    int const accent_light = (2126 * look.accent.r + 7152 * look.accent.g + 722 * look.accent.b) / 10000;
    Color const on_accent = accent_light > 140 ? Color::rgb(0x10, 0x12, 0x16) : Color::rgb(0xff, 0xff, 0xff);
    for (auto const& [stop, box] : m_boxes) {
        bool const here = stop == m_focus;
        bool const hovered = m_hover == stop;
        if (is_field(stop)) {
            Field const& its = m_fields[stop == Stop::Password ? 1 : 0];
            std::u32string const words = shown(stop);
            if (signs_in()) {
                Rect const name { box.x, box.y - px(20), box.width, px(18) };
                chrome_draw_text(target, label(stop), static_cast<float>(name.x), chrome_centered_baseline(name, size), size, look.muted);
            }
            target.fill_round_box(box, px(6), here ? px(2) : hair, here ? look.accent : look.border, look.field_background);
            Rect const inside { box.x + px(10), box.y + px(4), box.width - px(20), box.height - px(8) };
            std::optional<Rect> const clip = target.clip();
            target.set_clip(inside);
            float const left = static_cast<float>(inside.x) - its.scroll;
            auto const x_of = [&](std::size_t at) { return left + chrome_text_width(std::u32string_view(words).substr(0, at), size); };
            std::size_t const from = its.selection.start;
            std::size_t const to = its.selection.end;
            if (here && from != to) {
                int const start = static_cast<int>(std::floor(x_of(from)));
                target.fill_rect(Rect { start, inside.y + px(3), static_cast<int>(std::ceil(x_of(to))) - start, inside.height - px(6) },
                    Color::rgba(look.accent.r, look.accent.g, look.accent.b, 0x60));
            }
            chrome_draw_text(target, words, left, chrome_centered_baseline(box, size), size, look.text);
            if (here)
                target.fill_rect(Rect { static_cast<int>(std::lround(x_of(its.selection.focus()))), inside.y + px(3), hair, inside.height - px(6) }, look.accent);
            target.set_clip(clip);
            continue;
        }
        if (stop == Stop::Silence) {
            Rect const square { box.x, box.y + (box.height - px(16)) / 2, px(16), px(16) };
            target.fill_round_box(square, px(4), hair, m_silence ? look.accent : hovered ? look.muted : look.border, m_silence ? look.accent : look.field_background);
            if (m_silence)
                target.fill_round_rect(Rect { square.x + px(5), square.y + px(5), square.width - 2 * px(5), square.height - 2 * px(5) }, px(2), on_accent);
            Rect const words { square.right() + px(8), box.y, box.right() - square.right() - px(8), box.height };
            chrome_draw_text(target, chrome_ellipsize(label(stop), static_cast<float>(words.width) + 1, size), static_cast<float>(words.x),
                chrome_centered_baseline(words, size), size, look.muted);
            if (here)
                ring(square, px(4));
            continue;
        }
        bool const primary = stop == Stop::Accept;
        target.fill_round_box(box, px(6), hair, primary ? look.accent : look.border, primary ? look.accent : hovered ? look.highlight : look.field_background);
        if (primary && hovered)
            target.fill_round_rect(box, px(6), Color::rgba(0xff, 0xff, 0xff, 0x26));
        std::u32string const words = label(stop);
        chrome_draw_text(target, words, static_cast<float>(box.x) + (static_cast<float>(box.width) - chrome_text_width(words, size)) / 2,
            chrome_centered_baseline(box, size), size, primary ? on_accent : look.text);
        if (here)
            ring(box, px(6));
    }
}

std::pair<std::size_t, std::size_t> DialogSheet::selected() const { return { field().selection.start, field().selection.end }; }

// The place between two characters nearest to a point across the field.
std::size_t DialogSheet::offset_at(int x) const
{
    float const size = m_look.font_size * m_look.scale;
    float const at = static_cast<float>(x) - static_cast<float>(box_of(m_focus).x) - std::round(10 * m_look.scale) + field().scroll;
    std::u32string const words = shown(m_focus);
    std::size_t place = 0;
    float before = 0;
    while (place < words.size()) {
        std::size_t const next = field_edit::next_character(words, place);
        float const after = chrome_text_width(std::u32string_view(words).substr(0, next), size);
        if (at < (before + after) / 2)
            break;
        place = next;
        before = after;
    }
    return place;
}

void DialogSheet::mouse_move(int x, int y)
{
    if (m_dragging) {
        field().selection = field_edit::moved(field().selection, offset_at(x), true);
        return;
    }
    m_hover.reset();
    for (auto const& [stop, box] : m_boxes) {
        if (box.contains(x, y))
            m_hover = stop;
    }
}

DialogSheetAction DialogSheet::mouse_down(int x, int y, bool extend)
{
    for (auto const& [stop, box] : m_boxes) {
        if (!box.contains(x, y))
            continue;
        if (is_field(stop)) {
            m_focus = stop;
            m_dragging = true;
            field().selection = field_edit::moved(field().selection, offset_at(x), extend);
            return {};
        }
        return press(stop);
    }
    return {};
}

DialogSheetAction DialogSheet::answered(bool accepted) const
{
    DialogSheetAction action;
    action.kind = DialogSheetAction::Kind::Answer;
    action.answer.accepted = accepted;
    action.answer.silence = m_silence;
    if (accepted && has_fields())
        action.answer.text = to_utf8(m_fields[0].text);
    if (accepted && signs_in())
        action.answer.password = to_utf8(m_fields[1].text);
    return action;
}

DialogSheetAction DialogSheet::press(Stop stop)
{
    switch (stop) {
    case Stop::Field:
    case Stop::Password: break;
    case Stop::Silence:
        m_focus = Stop::Silence;
        m_silence = !m_silence;
        break;
    case Stop::Cancel: return answered(false);
    case Stop::Accept: return answered(true);
    }
    return {};
}

void DialogSheet::put(std::u32string_view text)
{
    auto const [from, to] = selected();
    if (field().text.size() - (to - from) + text.size() > most_field)
        return;
    field_edit::Edit edit = field_edit::replace(field().text, from, to, text);
    field().text = std::move(edit.text);
    field().selection = { edit.caret, edit.caret, Direction::None };
}

void DialogSheet::insert(std::u32string_view text)
{
    if (!is_field(m_focus))
        return;
    // The field is one line: what is pasted loses its line breaks.
    std::u32string kept;
    for (char32_t const c : text) {
        if (c >= 0x20 && c != 0x7F)
            kept.push_back(c);
    }
    put(kept);
}

void DialogSheet::text(char32_t code_point)
{
    if (is_field(m_focus) && code_point >= 0x20 && code_point != 0x7F)
        put(std::u32string_view(&code_point, 1));
}

bool DialogSheet::key(platform::KeyEvent const& key, DialogSheetAction& action)
{
    using platform::Key;
    bool const in_field = is_field(m_focus);
    bool const hidden = m_focus == Stop::Password;
    if (key.alt)
        return false;
    if (key.ctrl) {
        // The field's chords are its own; the window's go on to it.
        if (!in_field)
            return false;
        auto const [from, to] = selected();
        switch (key.key) {
        case Key::Letter:
            if (key.shift)
                return false;
            if (key.letter == U'A') {
                field().selection = { 0, field().text.size(), Direction::Forward };
                return true;
            }
            if (key.letter == U'V') {
                action.kind = DialogSheetAction::Kind::Paste;
                return true;
            }
            if (key.letter == U'C' || key.letter == U'X') {
                if (from == to || hidden) // a password is not given out
                    return true;
                action.kind = DialogSheetAction::Kind::Copy;
                action.text = to_utf8(std::u32string_view(field().text).substr(from, to - from));
                if (key.letter == U'X')
                    put({});
                return true;
            }
            return false;
        case Key::Left: field().selection = field_edit::moved(field().selection, hidden ? 0 : field_edit::previous_word_start(field().text, field().selection.focus()), key.shift); return true;
        case Key::Right: field().selection = field_edit::moved(field().selection, hidden ? field().text.size() : field_edit::next_word_end(field().text, field().selection.focus()), key.shift); return true;
        case Key::Backspace:
        case Key::Delete:
            if (from == to)
                field().selection = field_edit::moved(field().selection, key.key == Key::Backspace ? (hidden ? 0 : field_edit::previous_word_start(field().text, from))
                                                                                                    : (hidden ? field().text.size() : field_edit::next_word_end(field().text, to)), true);
            put({});
            return true;
        default: return false;
        }
    }
    std::vector<Stop> const order = stops();
    std::size_t const at = static_cast<std::size_t>(std::ranges::find(order, m_focus) - order.begin());
    switch (key.key) {
    case Key::Escape: action = answered(!asks_yes_or_no()); return true;
    case Key::Enter: action = m_focus == Stop::Cancel ? answered(false) : answered(true); return true;
    case Key::Tab: m_focus = order[(at + (key.shift ? order.size() - 1 : 1)) % order.size()]; return true;
    case Key::Space:
        if (!in_field)
            action = press(m_focus);
        return true;
    default: break;
    }
    if (!in_field)
        return true; // everything else the sheet keeps from the page under it
    auto const [from, to] = selected();
    switch (key.key) {
    case Key::Left:
        field().selection = field_edit::moved(field().selection, from != to && !key.shift ? from : field_edit::previous_character(field().text, field().selection.focus()), key.shift);
        break;
    case Key::Right:
        field().selection = field_edit::moved(field().selection, from != to && !key.shift ? to : field_edit::next_character(field().text, field().selection.focus()), key.shift);
        break;
    case Key::Home:
    case Key::Up: field().selection = field_edit::moved(field().selection, 0, key.shift); break;
    case Key::End:
    case Key::Down: field().selection = field_edit::moved(field().selection, field().text.size(), key.shift); break;
    case Key::Backspace:
    case Key::Delete:
        if (from == to)
            field().selection = field_edit::moved(field().selection, key.key == Key::Backspace ? field_edit::previous_character(field().text, from) : field_edit::next_character(field().text, to), true);
        put({});
        break;
    default: break; // the characters arrive as text
    }
    return true;
}

namespace {

std::string_view name_of(int stop)
{
    static constexpr std::string_view names[] = { "field", "password", "silence", "cancel", "ok" };
    return names[stop];
}

}

std::vector<std::pair<std::string, Rect>> DialogSheet::controls() const
{
    std::vector<std::pair<std::string, Rect>> all;
    for (auto const& [stop, box] : m_boxes)
        all.emplace_back(name_of(static_cast<int>(stop)), box);
    return all;
}

std::u32string DialogSheet::control_label(std::string_view name) const
{
    for (Stop const stop : stops()) {
        if (name == name_of(static_cast<int>(stop)))
            return label(stop);
    }
    return {};
}

std::string DialogSheet::focus_name() const { return std::string(name_of(static_cast<int>(m_focus))); }
std::string DialogSheet::field_text() const { return to_utf8(m_fields[0].text); }

}
