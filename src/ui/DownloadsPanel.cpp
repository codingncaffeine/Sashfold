#include "ui/DownloadsPanel.h"

#include "core/Unicode.h"
#include "ui/ChromeText.h"

#include <algorithm>
#include <cmath>

namespace sashfold::ui {

using platform::Key;
using platform::KeyEvent;

namespace {

// In CSS px.
constexpr int head_height = 44;
constexpr int row_height = 64;
constexpr int foot_height = 44;
constexpr int empty_height = 64;
constexpr int button_side = 30;
constexpr std::string_view dot = " \xC2\xB7 ";

bool same(DownloadsPanelRow const& a, DownloadsPanelRow const& b)
{
    DownloadEntry const& x = a.download.entry;
    DownloadEntry const& y = b.download.entry;
    return x.id == y.id && x.state == y.state && x.bytes == y.bytes && x.total == y.total && x.file_name == y.file_name && x.error == y.error
        && x.path == y.path && a.download.when == b.download.when && a.download.there == b.download.there
        && a.opens_when_done == b.opens_when_done && std::lround(a.download.speed) == std::lround(b.download.speed);
}

bool light(Color color) { return color.r * 299 + color.g * 587 + color.b * 114 > 128000; }

}

std::vector<DownloadEntry> downloads_for_panel(std::vector<DownloadEntry> entries)
{
    std::size_t const waiting = std::min(downloads_panel_rows,
        static_cast<std::size_t>(std::ranges::count_if(entries, &DownloadEntry::unfinished)));
    std::size_t room_for_waiting = waiting;
    std::size_t room_for_others = downloads_panel_rows - waiting;
    std::vector<DownloadEntry> out;
    for (DownloadEntry& entry : entries) {
        std::size_t& room = entry.unfinished() ? room_for_waiting : room_for_others;
        if (room == 0)
            continue;
        --room;
        out.push_back(std::move(entry));
    }
    return out;
}

std::string download_status_words(DownloadsPanelRow const& row)
{
    DownloadEntry const& entry = row.download.entry;
    std::string const amount
        = download_size_words(entry.bytes) + (entry.total != 0 ? " of " + download_size_words(entry.total) : std::string());
    switch (entry.state) {
    case DownloadState::Downloading: {
        // (Why it waits, while it waits to be tried again.)
        std::string out = !entry.error.empty() ? entry.error : entry.bytes == 0 && entry.total == 0 ? std::string("Connecting\xE2\x80\xA6") : amount;
        if (entry.error.empty() && row.download.speed >= 1) {
            out += std::string(dot) + download_size_words(static_cast<std::uint64_t>(row.download.speed)) + "/s";
            if (std::string const left = entry.total > entry.bytes ? download_time_left(entry.total - entry.bytes, row.download.speed) : std::string();
                !left.empty())
                out += std::string(dot) + left;
        }
        return row.opens_when_done ? out + std::string(dot) + "opens when done" : out;
    }
    case DownloadState::Waiting: {
        std::string const out = "Waiting for its turn" + (entry.bytes != 0 ? std::string(dot) + amount : std::string());
        return row.opens_when_done ? out + std::string(dot) + "opens when done" : out;
    }
    case DownloadState::Paused: return "Paused" + std::string(dot) + amount;
    case DownloadState::Canceled: return "Canceled";
    case DownloadState::Failed: return entry.error.empty() ? std::string("It could not be downloaded.") : entry.error;
    case DownloadState::Done: break;
    }
    if (!row.download.there)
        return "The file is no longer there";
    return download_size_words(entry.bytes) + (row.download.when.empty() ? std::string() : std::string(dot) + row.download.when);
}

DownloadsPanel::DownloadsPanel()
    : ControlPicker({})
{
}

bool DownloadsPanel::show(std::vector<DownloadsPanelRow> rows)
{
    if (std::ranges::equal(rows, m_rows, same))
        return false;
    std::optional<std::size_t> const was_at = stop_of(m_focused);
    std::optional<Stop> const was = was_at ? std::optional(m_stops[*was_at]) : std::nullopt;
    m_rows = std::move(rows);
    make_stops();
    if (!m_focused || stop_of(m_focused))
        return true;
    // What had the focus is gone. A pause button is a resume button now: the
    // focus goes to the first button of that row. Or its row left the list:
    // to the same button of the row in its place, or else that row's first.
    auto stands_in = std::ranges::find_if(m_stops, [&](Stop const& stop) { return !stop.whole_row && stop.asked.id == m_focused->id; });
    if (stands_in == m_stops.end() && was && !m_rows.empty()) {
        std::size_t const row = std::min(was->row, m_rows.size() - 1);
        stands_in = std::ranges::find_if(m_stops, [&](Stop const& stop) { return stop.row == row && stop.asked.act == was->asked.act; });
        if (stands_in == m_stops.end())
            stands_in = std::ranges::find(m_stops, row, &Stop::row);
    }
    m_focused = stands_in != m_stops.end() ? std::optional(stands_in->asked) : std::optional(m_stops.front().asked);
    return true;
}

bool DownloadsPanel::has_unknown() const
{
    return std::ranges::any_of(m_rows, [](DownloadsPanelRow const& row) {
        return row.download.entry.state == DownloadState::Downloading && row.download.entry.total == 0;
    });
}

bool DownloadsPanel::move_unknown(float place) { return std::exchange(m_unknown_at, place) != place && has_unknown(); }

void DownloadsPanel::animate(std::shared_ptr<DownloadBarKit const> kit)
{
    m_kit = std::move(kit);
    if (!m_kit)
        m_bars.clear();
    for (auto& [id, bar] : m_bars)
        bar.set_look(m_kit->look);
}

bool DownloadsPanel::advance_bars(double now_ms, bool still)
{
    if (!m_kit)
        return false;
    bool moved = false;
    std::erase_if(m_bars, [this](auto const& one) {
        return std::ranges::none_of(m_rows, [&](DownloadsPanelRow const& row) { return row.download.entry.id == one.first && row.download.entry.unfinished(); });
    });
    for (DownloadsPanelRow const& row : m_rows) {
        DownloadEntry const& entry = row.download.entry;
        if (!entry.unfinished())
            continue;
        auto const [bar, fresh] = m_bars.try_emplace(entry.id);
        if (fresh)
            bar->second.set_look(m_kit->look);
        DownloadBar::State state;
        state.fraction = entry.total == 0 ? -1.0f : static_cast<float>(static_cast<double>(entry.bytes) / static_cast<double>(entry.total));
        state.mood = entry.state == DownloadState::Downloading && entry.error.empty() ? DownloadBar::Mood::Moving
            : entry.state == DownloadState::Paused                                     ? DownloadBar::Mood::Paused
                                                                                       : DownloadBar::Mood::Stalled;
        state.haste = DownloadBar::haste_of(row.download.speed);
        moved |= bar->second.advance(now_ms, state, still) || fresh;
    }
    return moved;
}

bool DownloadsPanel::bars_move(bool still) const
{
    return std::ranges::any_of(m_bars, [still](auto const& one) { return one.second.moving(still); });
}

std::string DownloadsPanel::rows_text() const
{
    std::string out;
    for (DownloadsPanelRow const& row : m_rows)
        out += (out.empty() ? "" : " | ") + row.download.entry.file_name + ": " + download_status_words(row);
    return out;
}

// Everything that can be pressed, in the order the Tab key goes through it.
void DownloadsPanel::make_stops()
{
    m_stops.clear();
    std::size_t coming = 0;
    std::size_t held = 0;
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        DownloadRow const& row = m_rows[i].download;
        DownloadEntry const& entry = row.entry;
        auto const add = [&](Act act, Icon icon, std::string words) {
            m_stops.push_back(Stop { { act, entry.id }, i, false, icon, std::move(words) + " " + entry.file_name, {} });
        };
        auto const add_row = [&](Act act) { m_stops.push_back(Stop { { act, entry.id }, i, true, Icon::Page, entry.file_name, {} }); };
        bool const can_ask = !entry.url.empty();
        switch (entry.state) {
        case DownloadState::Downloading:
            ++coming;
            add_row(Act::Later);
            add(Act::Pause, Icon::Pause, "Pause");
            add(Act::Cancel, Icon::Close, "Cancel");
            break;
        case DownloadState::Waiting:
            ++coming;
            add_row(Act::Later);
            add(Act::Now, Icon::Play, "Start now:");
            add(Act::Cancel, Icon::Close, "Cancel");
            break;
        case DownloadState::Paused:
            ++held;
            add(Act::Resume, Icon::Play, "Resume");
            add(Act::Cancel, Icon::Close, "Cancel");
            break;
        case DownloadState::Failed:
        case DownloadState::Canceled:
            if (can_ask)
                add(Act::Resume, Icon::Reload, "Retry");
            add(Act::Remove, Icon::Close, "Remove from the list:");
            break;
        case DownloadState::Done:
            if (row.there) {
                add_row(Act::Open);
                add(Act::Folder, Icon::Folder, "Show in its folder:");
            } else if (can_ask) {
                add(Act::Again, Icon::Reload, "Download again:");
            }
            add(Act::Remove, Icon::Close, "Remove from the list:");
            break;
        }
    }
    m_stops.push_back(Stop { { Act::ShowAll, 0 }, m_rows.size(), false, Icon::Page, "Show all downloads", {} });
    if (coming >= 2)
        m_stops.push_back(Stop { { Act::PauseAll, 0 }, m_rows.size(), false, Icon::Pause, "Pause all", {} });
    else if (coming == 0 && held >= 2)
        m_stops.push_back(Stop { { Act::ResumeAll, 0 }, m_rows.size(), false, Icon::Play, "Resume all", {} });
    // Every one that is over goes off the list at once, shown here or not;
    // the files stay, and so does what is still to come.
    if (coming + held < m_rows.size())
        m_stops.push_back(Stop { { Act::ClearAll, 0 }, m_rows.size(), false, Icon::Close, "Clear all", {} });
}

std::pair<int, int> DownloadsPanel::size() const
{
    return { width, head_height + (m_rows.empty() ? empty_height : static_cast<int>(m_rows.size()) * row_height) + foot_height };
}

void DownloadsPanel::lay_out()
{
    if (m_stops.empty())
        make_stops();
    int const top = m_box.y + px(head_height);
    m_row_boxes.clear();
    for (std::size_t i = 0; i < m_rows.size(); ++i)
        m_row_boxes.push_back(Rect { m_box.x + px(6), top + static_cast<int>(i) * px(row_height), m_box.width - 2 * px(6), px(row_height) });
    int const foot = m_box.bottom() - px(foot_height);
    int const side = px(button_side);
    // At the foot, the way to the whole list is on the left and what is done
    // to all of them on the right, in the order the Tab key has them.
    int foot_end = m_box.right() - px(8);
    for (std::size_t i = m_stops.size(); i-- > 0 && m_stops[i].row >= m_rows.size();) {
        Stop& stop = m_stops[i];
        int const wide = static_cast<int>(std::ceil(chrome_text_width(decode_utf8(stop.name), text_size()))) + 2 * px(10);
        bool const whole_list = stop.asked.act == Act::ShowAll;
        stop.box = Rect { whole_list ? m_box.x + px(8) : foot_end - wide, foot + px(7), wide, px(foot_height - 14) };
        if (!whole_list)
            foot_end -= wide + px(4);
    }
    for (std::size_t i = 0; i < m_stops.size(); ++i) {
        Stop& stop = m_stops[i];
        if (stop.row < m_rows.size()) {
            Rect const& row = m_row_boxes[stop.row];
            if (stop.whole_row) {
                stop.box = row;
                continue;
            }
            // The buttons stand at the row's right end, in their order.
            int after = 0;
            for (std::size_t j = i + 1; j < m_stops.size() && m_stops[j].row == stop.row; ++j)
                ++after;
            stop.box = Rect { row.right() - px(6) - (after + 1) * side - after * px(2), row.y + (row.height - side) / 2, side, side };
        }
    }
}

std::optional<std::size_t> DownloadsPanel::stop_at(int x, int y) const
{
    // (A row's buttons lie on the row, and come after it.)
    for (std::size_t i = m_stops.size(); i-- > 0;) {
        if (m_stops[i].box.contains(x, y))
            return i;
    }
    return std::nullopt;
}

std::optional<std::size_t> DownloadsPanel::stop_of(std::optional<Asked> const& asked) const
{
    if (!asked)
        return std::nullopt;
    auto const at = std::ranges::find(m_stops, *asked, &Stop::asked);
    return at == m_stops.end() ? std::nullopt : std::optional(static_cast<std::size_t>(at - m_stops.begin()));
}

void DownloadsPanel::press(int x, int y)
{
    if (std::optional<std::size_t> const at = stop_at(x, y)) {
        m_asked = m_stops[*at].asked;
        m_focused = m_asked;
    }
}

bool DownloadsPanel::hover(int x, int y)
{
    std::optional<std::size_t> const at = stop_at(x, y);
    std::optional<Asked> const lit = at ? std::optional(m_stops[*at].asked) : std::nullopt;
    return std::exchange(m_lit, lit) != lit;
}

void DownloadsPanel::press_key(KeyEvent const& key)
{
    if (m_stops.empty())
        return;
    std::size_t const count = m_stops.size();
    std::optional<std::size_t> const at = stop_of(m_focused);
    auto const go = [&](std::size_t to) { m_focused = m_stops[to].asked; };
    switch (key.key) {
    case Key::Tab: go(!at ? 0 : (*at + (key.shift ? count - 1 : 1)) % count); return;
    case Key::Right: go(!at ? 0 : std::min(*at + 1, count - 1)); return;
    case Key::Left: go(!at || *at == 0 ? 0 : *at - 1); return;
    case Key::Home: go(0); return;
    case Key::End: go(count - 1); return;
    case Key::Down:
    case Key::Up: {
        // To the first thing of the next row, or of the one before.
        if (!at) {
            go(0);
            return;
        }
        std::size_t const row = m_stops[*at].row;
        if (key.key == Key::Down) {
            auto const next = std::ranges::find_if(m_stops, [row](Stop const& stop) { return stop.row > row; });
            if (next != m_stops.end())
                m_focused = next->asked;
        } else if (row > 0) {
            auto const above = std::ranges::find(m_stops, row - 1, &Stop::row);
            if (above != m_stops.end())
                m_focused = above->asked;
        }
        return;
    }
    case Key::Enter:
    case Key::Space:
        if (at)
            m_asked = m_stops[*at].asked;
        return;
    case Key::Delete:
        // What the row's last button does: given up, or off the list.
        if (at && m_stops[*at].row < m_rows.size()) {
            std::size_t last = *at;
            while (last + 1 < count && m_stops[last + 1].row == m_stops[*at].row)
                ++last;
            m_asked = m_stops[last].asked;
        }
        return;
    default: return;
    }
}

void DownloadsPanel::paint_inside(Bitmap& target) const
{
    float const size = text_size();
    float const small = std::max(1.0f, size - static_cast<float>(px(1)));
    bool const dark = !light(m_look.background);
    Color const wrong = dark ? Color::rgb(0xff, 0x8a, 0x80) : Color::rgb(0xc6, 0x28, 0x28);
    auto const line = [&](int y) { target.fill_rect(Rect { m_box.x + px(1), y, m_box.width - 2 * px(1), std::max(1, px(1)) }, m_look.border); };
    auto const words = [&](std::string const& text, int x, float baseline, int room, float at_size, Color color, bool bold = false) {
        chrome_draw_text(target, chrome_ellipsize(decode_utf8(text), static_cast<float>(room), at_size), static_cast<float>(x), baseline, at_size, color, bold);
    };

    Rect const head { m_box.x + px(16), m_box.y, m_box.width - px(32), px(head_height) };
    words("Downloads", head.x, chrome_centered_baseline(head, size), head.width, size, m_look.text, true);
    line(m_box.y + px(head_height) - px(1));
    line(m_box.bottom() - px(foot_height));

    if (m_rows.empty()) {
        Rect const room { m_box.x, m_box.y + px(head_height), m_box.width, px(empty_height) };
        draw_centered(target, U"Nothing has been downloaded yet.", room, m_look.muted);
    }
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        DownloadEntry const& entry = m_rows[i].download.entry;
        Rect const& row = m_row_boxes[i];
        bool const usable = entry.state == DownloadState::Done && m_rows[i].download.there;
        bool const barred = entry.unfinished();
        int buttons = row.right();
        for (Stop const& stop : m_stops) {
            if (stop.row != i)
                continue;
            if (stop.whole_row && m_lit && m_lit->id == entry.id)
                target.fill_round_rect(Rect { row.x, row.y + px(3), row.width, row.height - px(6) }, px(7), m_look.field_background);
            if (stop.whole_row && m_focused == stop.asked)
                target.fill_round_box(Rect { row.x, row.y + px(3), row.width, row.height - px(6) }, px(7), std::max(1, px(2)), m_look.accent,
                    Color::rgba(0, 0, 0, 0));
            if (!stop.whole_row)
                buttons = std::min(buttons, stop.box.x);
        }
        draw_icon(target, Icon::Page, Rect { row.x + px(8), row.y, px(24), row.height }, px(20), usable || barred ? m_look.text : m_look.disabled);
        int const left = row.x + px(42);
        int const room = std::max(1, buttons - px(10) - left);
        // The name, the bar while there is one, and the words under them.
        Rect const name_line { left, row.y + px(barred ? 6 : 12), room, px(20) };
        Rect const word_line { left, row.y + px(barred ? 42 : 32), room, px(18) };
        words(entry.file_name, left, chrome_centered_baseline(name_line, size), room, size, usable || barred ? m_look.text : m_look.muted);
        if (auto const bar = m_bars.find(entry.id); barred && m_kit && bar != m_bars.end()) {
            bar->second.paint(target, row, Rect { left, row.y + px(29), room, px(11) }, m_look.scale, m_look.accent, m_look.field_background,
                m_look.muted, &m_kit->pictures);
        } else if (barred) {
            Rect const track { left, row.y + px(31), room, std::max(2, px(4)) };
            int const round = track.height / 2;
            target.fill_round_rect(track, round, m_look.border);
            Rect filled = track;
            if (entry.total != 0) {
                filled.width = static_cast<int>(static_cast<double>(track.width) * std::min(1.0, static_cast<double>(entry.bytes) / static_cast<double>(entry.total)));
            } else if (entry.state == DownloadState::Downloading) {
                filled.width = std::max(1, track.width * 2 / 5);
                filled.x += static_cast<int>(std::lround(static_cast<float>(track.width - filled.width) * m_unknown_at));
            } else {
                filled.width = 0;
            }
            if (filled.width > 0)
                target.fill_round_rect(filled, round, entry.state == DownloadState::Downloading ? m_look.accent : m_look.muted);
        }
        bool const bad = entry.state == DownloadState::Failed || !entry.error.empty();
        words(download_status_words(m_rows[i]), left, chrome_centered_baseline(word_line, small), room, small, bad ? wrong : m_look.muted);
    }
    for (Stop const& stop : m_stops) {
        if (stop.whole_row)
            continue;
        bool const lit = m_lit == stop.asked;
        bool const focused = m_focused == stop.asked;
        if (lit)
            target.fill_round_rect(stop.box, px(6), m_look.highlight);
        if (focused)
            target.fill_round_box(stop.box, px(6), std::max(1, px(2)), m_look.accent, lit ? m_look.highlight : Color::rgba(0, 0, 0, 0));
        Color const ink = lit ? m_look.highlight_text : m_look.text;
        if (stop.row < m_rows.size())
            draw_icon(target, stop.icon, stop.box, px(16), ink);
        else
            draw_centered(target, decode_utf8(stop.name), stop.box, ink);
    }
}

std::vector<PickerPart> DownloadsPanel::parts() const
{
    std::vector<PickerPart> out;
    for (std::size_t i = 0; i < m_stops.size(); ++i) {
        Stop const& stop = m_stops[i];
        PickerPart part;
        part.name = stop.name;
        part.key = std::to_string(static_cast<int>(stop.asked.act)) + ":" + std::to_string(stop.asked.id);
        // How a file stands is told with the first thing of its row.
        if (stop.row < m_rows.size() && (i == 0 || m_stops[i - 1].row != stop.row))
            part.value = download_status_words(m_rows[stop.row]);
        part.box = stop.box;
        part.focused = m_focused == stop.asked;
        out.push_back(std::move(part));
    }
    return out;
}

}
