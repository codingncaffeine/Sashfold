#include "ui/ControlPickers.h"

#include "core/Unicode.h"
#include "css/ColorInput.h"
#include "css/ColorSpaces.h"
#include "css/StyleResolver.h"
#include "dom/Forms.h"
#include "js/IntlData.h"
#include "ui/ChromeText.h"
#include "ui/Icons.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace sashfold::ui {

using platform::Key;
using platform::KeyEvent;

int ControlPicker::px(float css) const { return static_cast<int>(std::lround(css * m_look.scale)); }

void ControlPicker::place(Rect const& control, Rect const& area, ChooserLook const& look)
{
    m_look = look;
    auto const [width, height] = size();
    Rect box { control.x, control.bottom() + px(4), px(static_cast<float>(width)), px(static_cast<float>(height)) };
    int const under = area.bottom() - control.bottom();
    int const over = control.y - area.y;
    if (box.height + px(4) > under && over > under)
        box.y = control.y - px(4) - box.height;
    box.x = std::clamp(box.x, area.x, std::max(area.x, area.right() - box.width));
    box.y = std::clamp(box.y, area.y, std::max(area.y, area.bottom() - box.height));
    m_box = box;
    lay_out();
}

void ControlPicker::paint(Bitmap& target) const
{
    int const radius = px(10);
    for (int i = 1; i <= 4; ++i)
        target.fill_round_rect(Rect { m_box.x - i, m_box.y - i + px(2), m_box.width + 2 * i, m_box.height + 2 * i }, radius + i,
            Color::rgba(0, 0, 0, static_cast<std::uint8_t>(0x18 - i * 4)));
    paint_again(target);
}

void ControlPicker::paint_again(Bitmap& target) const
{
    target.fill_round_box(m_box, px(10), std::max(1, px(1)), m_look.border, m_look.background);
    paint_inside(target);
}

void ControlPicker::draw_centered(Bitmap& target, std::u32string_view text, Rect const& box, Color color, bool bold) const
{
    float const size = text_size();
    chrome_draw_text(target, text, static_cast<float>(box.x) + (static_cast<float>(box.width) - chrome_text_width(text, size)) / 2,
        chrome_centered_baseline(box, size), size, color, bold);
}

void ControlPicker::key(KeyEvent const& key)
{
    if (key.key == Key::Escape) {
        m_value = m_first_value;
        m_done = true;
        return;
    }
    press_key(key);
}

namespace {

double const day_ms = 86400000.0;

// --- Colors -------------------------------------------------------------------

struct Hsv {
    double hue = 0; // degrees
    double saturation = 0;
    double value = 0;
};

Hsv hsv_of(double r, double g, double b)
{
    double const high = std::max({ r, g, b });
    double const low = std::min({ r, g, b });
    double const span = high - low;
    Hsv out;
    out.value = high;
    out.saturation = high > 0 ? span / high : 0;
    if (span > 0) {
        double const sixth = high == r ? (g - b) / span : high == g ? 2 + (b - r) / span : 4 + (r - g) / span;
        out.hue = std::fmod(sixth * 60 + 360, 360);
    }
    return out;
}

std::array<double, 3> rgb_of(Hsv const& hsv)
{
    auto const channel = [&](double n) {
        double const k = std::fmod(n + hsv.hue / 60, 6);
        return hsv.value - hsv.value * hsv.saturation * std::max(0.0, std::min({ k, 4 - k, 1.0 }));
    };
    return { channel(5), channel(3), channel(1) };
}

Color shown(std::array<double, 3> const& rgb, double alpha = 1)
{
    auto const byte = [](double c) { return static_cast<std::uint8_t>(std::lround(std::clamp(c, 0.0, 1.0) * 255)); };
    return Color::rgba(byte(rgb[0]), byte(rgb[1]), byte(rgb[2]), byte(alpha));
}

class ColorPicker final : public ControlPicker {
public:
    ColorPicker(std::string value, bool alpha, bool display_p3, std::vector<std::string> suggestions)
        : ControlPicker(std::move(value))
        , m_has_alpha(alpha)
        , m_wide(display_p3)
        , m_suggestions(std::move(suggestions))
    {
        if (m_suggestions.empty()) {
            // The colors reached for most, when the page suggests none.
            for (char const* const text : { "#000000", "#666666", "#ffffff", "#e53935", "#fb8c00", "#fdd835", "#43a047", "#00acc1", "#1e88e5", "#8e24aa" })
                m_suggestions.emplace_back(text);
        }
        if (m_suggestions.size() > 20)
            m_suggestions.resize(20);
        read(m_value);
    }

    void press(int x, int y) override
    {
        for (std::size_t i = 0; i < m_chips.size(); ++i) {
            if (m_chips[i].contains(x, y)) {
                read(m_suggestions[i]);
                write();
                return;
            }
        }
        m_held = m_square.contains(x, y) ? Stop::Square
            : m_hues.contains(x, y)      ? Stop::Hue
            : m_clear.contains(x, y)     ? Stop::Alpha
            : m_field.contains(x, y)     ? Stop::Field
                                         : Stop::None;
        if (m_held != Stop::None)
            focus(m_held);
        drag(x, y);
    }
    void drag(int x, int y) override
    {
        auto const share = [](int at, int from, int length) { return std::clamp(static_cast<double>(at - from) / std::max(1, length - 1), 0.0, 1.0); };
        if (m_held == Stop::Square) {
            m_hsv.saturation = share(x, m_square.x, m_square.width);
            m_hsv.value = 1 - share(y, m_square.y, m_square.height);
        } else if (m_held == Stop::Hue) {
            m_hsv.hue = share(x, m_hues.x, m_hues.width) * 359.9;
        } else if (m_held == Stop::Alpha) {
            m_alpha = std::round(share(x, m_clear.x, m_clear.width) * 100) / 100;
        } else {
            return;
        }
        write();
    }
    void release() override { m_held = Stop::None; }

    void text(char32_t code_point) override
    {
        if (code_point < 0x20 || code_point > 0x7E || m_typed.size() >= 48)
            return;
        if (m_focus != Stop::Field) {
            focus(Stop::Field);
            m_typed.clear();
        } else if (m_all) {
            m_typed.clear();
        }
        m_all = false;
        m_typed += code_point;
        take_typed();
    }

protected:
    std::string name() const override { return "Color"; }

    std::vector<PickerPart> parts() const override
    {
        auto const percent = [](double share) { return std::to_string(std::lround(share * 100)) + "%"; };
        auto const slider = [this](char const* name, std::string value, Rect const& box, double now, double most, Stop stop) {
            PickerPart part;
            part.kind = PickerPart::Kind::Slider;
            part.name = name;
            part.value = std::move(value);
            part.box = box;
            part.now = std::round(now);
            part.most = most;
            part.focused = m_focus == stop;
            return part;
        };
        std::vector<PickerPart> out;
        // (Two ways to go in one square: the place told is the saturation's,
        // and the words tell both.)
        out.push_back(slider("Saturation and brightness", "saturation " + percent(m_hsv.saturation) + ", brightness " + percent(m_hsv.value), m_square,
            m_hsv.saturation * 100, 100, Stop::Square));
        out.push_back(slider("Hue", std::to_string(std::lround(m_hsv.hue)) + " degrees", m_hues, m_hsv.hue, 360, Stop::Hue));
        if (m_has_alpha)
            out.push_back(slider("Opacity", percent(m_alpha), m_clear, m_alpha * 100, 100, Stop::Alpha));
        PickerPart field;
        field.kind = PickerPart::Kind::Field;
        field.name = "Color value";
        for (char32_t const c : m_typed)
            append_utf8(field.value, c);
        field.box = m_field;
        field.focused = m_focus == Stop::Field;
        out.push_back(std::move(field));
        for (std::size_t i = 0; i < m_chips.size(); ++i) {
            PickerPart chip;
            chip.kind = PickerPart::Kind::Choice;
            chip.group = "Colors";
            chip.name = m_suggestions[i];
            chip.box = m_chips[i];
            chip.focused = m_focus == Stop::Chips && m_at == i;
            out.push_back(std::move(chip));
        }
        return out;
    }

    std::pair<int, int> size() const override
    {
        int const rows = static_cast<int>((m_suggestions.size() + 9) / 10);
        return { 252, 12 + 140 + 12 + 14 + (m_has_alpha ? 26 : 0) + 12 + 28 + 10 + rows * 24 + 4 };
    }

    void lay_out() override
    {
        int const left = m_box.x + px(12);
        int const width = m_box.width - 2 * px(12);
        int y = m_box.y + px(12);
        m_square = Rect { left, y, width, px(140) };
        y += px(152);
        m_hues = Rect { left, y, width, px(14) };
        y += px(26);
        m_clear = m_has_alpha ? Rect { left, y, width, px(14) } : Rect {};
        if (m_has_alpha)
            y += px(26);
        m_chip = Rect { left, y, px(28), px(28) };
        m_field = Rect { left + px(36), y, width - px(36), px(28) };
        y += px(38);
        m_chips.clear();
        int const step = width / 10;
        for (std::size_t i = 0; i < m_suggestions.size(); ++i)
            m_chips.push_back(Rect { left + static_cast<int>(i % 10) * step + (step - px(18)) / 2, y + static_cast<int>(i / 10) * px(24), px(18), px(18) });
    }

    void paint_inside(Bitmap& target) const override
    {
        // The shades, worked out for a coarse grid of the square's pixels.
        std::array<double, 3> const pure = rgb_of({ m_hsv.hue, 1, 1 });
        std::vector<Color> row(static_cast<std::size_t>(std::max(0, m_square.width)));
        for (int y = 0; y < m_square.height; ++y) {
            double const value = 1 - static_cast<double>(y) / std::max(1, m_square.height - 1);
            for (int x = 0; x < m_square.width; ++x) {
                double const much = static_cast<double>(x) / std::max(1, m_square.width - 1);
                row[static_cast<std::size_t>(x)] = shown({ value * (1 - much + much * pure[0]), value * (1 - much + much * pure[1]), value * (1 - much + much * pure[2]) });
            }
            target.blend_row(m_square.x, m_square.y + y, row);
        }
        for (int x = 0; x < m_hues.width; ++x)
            target.fill_rect(Rect { m_hues.x + x, m_hues.y, 1, m_hues.height },
                shown(rgb_of({ 359.9 * x / std::max(1, m_hues.width - 1), 1, 1 })));
        std::array<double, 3> const now = rgb_of(m_hsv);
        if (m_has_alpha) {
            squares(target, m_clear);
            for (int x = 0; x < m_clear.width; ++x)
                target.fill_rect(Rect { m_clear.x + x, m_clear.y, 1, m_clear.height }, shown(now, static_cast<double>(x) / std::max(1, m_clear.width - 1)));
        }
        auto const knob = [&](int cx, int cy, Color fill, bool lit) {
            int const r = px(lit ? 8 : 7);
            target.fill_round_rect(Rect { cx - r - px(1), cy - r - px(1), 2 * (r + px(1)), 2 * (r + px(1)) }, r + px(1), lit ? m_look.accent : Color::rgba(0, 0, 0, 0x80));
            target.fill_round_rect(Rect { cx - r, cy - r, 2 * r, 2 * r }, r, Color::rgb(0xff, 0xff, 0xff));
            int const inner = r - px(2);
            target.fill_round_rect(Rect { cx - inner, cy - inner, 2 * inner, 2 * inner }, inner, fill);
        };
        auto const along = [](Rect const& bar, double share) { return bar.x + static_cast<int>(std::lround(share * (bar.width - 1))); };
        knob(along(m_square, m_hsv.saturation), m_square.y + static_cast<int>(std::lround((1 - m_hsv.value) * (m_square.height - 1))), shown(now), m_focus == Stop::Square);
        knob(along(m_hues, m_hsv.hue / 359.9), m_hues.y + m_hues.height / 2, shown(pure), m_focus == Stop::Hue);
        if (m_has_alpha)
            knob(along(m_clear, m_alpha), m_clear.y + m_clear.height / 2, shown(now), m_focus == Stop::Alpha);
        squares(target, m_chip);
        target.fill_round_box(m_chip, 0, std::max(1, px(1)), m_look.border, shown(now, m_alpha));
        target.fill_round_box(m_field, px(6), std::max(1, px(1)), m_focus == Stop::Field ? m_look.accent : m_look.border, m_look.field_background);
        Rect const words { m_field.x + px(8), m_field.y, m_field.width - px(16), m_field.height };
        std::u32string const typed = chrome_ellipsize(m_typed, static_cast<float>(words.width), text_size());
        float const wide = chrome_text_width(typed, text_size());
        if (m_focus == Stop::Field && m_all)
            target.fill_rect(Rect { words.x - px(1), words.y + px(6), static_cast<int>(wide) + px(2), words.height - px(12) }, m_look.highlight);
        chrome_draw_text(target, typed, static_cast<float>(words.x), chrome_centered_baseline(words, text_size()), text_size(),
            m_focus == Stop::Field && m_all ? m_look.highlight_text : m_look.text);
        if (m_focus == Stop::Field && !m_all)
            target.fill_rect(Rect { words.x + static_cast<int>(wide) + 1, words.y + px(6), std::max(1, px(1)), words.height - px(12) }, m_look.accent);
        for (std::size_t i = 0; i < m_chips.size(); ++i) {
            bool const lit = m_focus == Stop::Chips && m_at == i;
            Rect const& chip = m_chips[i];
            if (lit)
                target.fill_round_rect(Rect { chip.x - px(3), chip.y - px(3), chip.width + 2 * px(3), chip.height + 2 * px(3) }, px(6), m_look.accent);
            target.fill_round_box(chip, px(4), std::max(1, px(1)), m_look.border, css::color_well_color(m_suggestions[i]));
        }
    }

    void press_key(KeyEvent const& key) override
    {
        double const step = key.shift ? 0.1 : 0.01;
        double const across = key.key == Key::Right ? step : key.key == Key::Left ? -step : 0;
        double const up = key.key == Key::Up ? step : key.key == Key::Down ? -step : 0;
        switch (key.key) {
        case Key::Enter:
            if (m_focus == Stop::Chips && m_at < m_suggestions.size()) {
                read(m_suggestions[m_at]);
                write();
            }
            m_done = true;
            return;
        case Key::Space:
            if (m_focus == Stop::Chips && m_at < m_suggestions.size()) {
                read(m_suggestions[m_at]);
                write();
            }
            return;
        case Key::Tab: {
            std::vector<Stop> stops { Stop::Square, Stop::Hue };
            if (m_has_alpha)
                stops.push_back(Stop::Alpha);
            stops.push_back(Stop::Field);
            stops.push_back(Stop::Chips);
            std::size_t const at = static_cast<std::size_t>(std::find(stops.begin(), stops.end(), m_focus) - stops.begin());
            focus(stops[(at + (key.shift ? stops.size() - 1 : 1)) % stops.size()]);
            return;
        }
        case Key::Backspace:
            if (m_focus != Stop::Field)
                return;
            if (m_all)
                m_typed.clear();
            else if (!m_typed.empty())
                m_typed.pop_back();
            m_all = false;
            take_typed();
            return;
        default: break;
        }
        if (across == 0 && up == 0)
            return;
        switch (m_focus) {
        case Stop::Square:
            m_hsv.saturation = std::clamp(m_hsv.saturation + across, 0.0, 1.0);
            m_hsv.value = std::clamp(m_hsv.value + up, 0.0, 1.0);
            break;
        case Stop::Hue: m_hsv.hue = std::clamp(m_hsv.hue + (across + up) * 100, 0.0, 359.9); break;
        case Stop::Alpha: m_alpha = std::clamp(m_alpha + across + up, 0.0, 1.0); break;
        case Stop::Chips: {
            int const by = across > 0 ? 1 : across < 0 ? -1 : up < 0 ? 10 : -10;
            int const to = static_cast<int>(m_at) + by;
            if (to >= 0 && to < static_cast<int>(m_suggestions.size()))
                m_at = static_cast<std::size_t>(to);
            return;
        }
        default: return;
        }
        write();
    }

private:
    enum class Stop : std::uint8_t { None, Square, Hue, Alpha, Field, Chips };

    void focus(Stop stop)
    {
        m_focus = stop;
        m_all = stop == Stop::Field;
    }

    void squares(Bitmap& target, Rect const& at) const
    {
        int const step = px(5);
        for (int y = 0; y < at.height; y += step) {
            for (int x = 0; x < at.width; x += step)
                target.fill_rect(Rect { at.x + x, at.y + y, std::min(step, at.width - x), std::min(step, at.height - y) },
                    ((x + y) / step) % 2 == 0 ? Color::rgb(0xff, 0xff, 0xff) : Color::rgb(0xc8, 0xc8, 0xc8));
        }
    }

    // Takes a color in; one with no hue of its own leaves the hue where it was.
    void read(std::string const& text)
    {
        css::ColorF const color = css::parse_color_text_wide(text).value_or(css::ColorF {});
        double const hue = m_hsv.hue;
        m_hsv = hsv_of(std::clamp(static_cast<double>(color.r), 0.0, 1.0), std::clamp(static_cast<double>(color.g), 0.0, 1.0), std::clamp(static_cast<double>(color.b), 0.0, 1.0));
        if (m_hsv.saturation == 0)
            m_hsv.hue = hue;
        m_alpha = m_has_alpha ? std::clamp(static_cast<double>(color.alpha), 0.0, 1.0) : 1;
        show_typed();
    }

    void write()
    {
        std::array<double, 3> const rgb = rgb_of(m_hsv);
        char text[96];
        std::snprintf(text, sizeof text, "color(srgb %.5f %.5f %.5f / %.3f)", rgb[0], rgb[1], rgb[2], m_alpha);
        m_value = css::color_well_value(text, m_has_alpha, m_wide);
        show_typed();
    }

    // What the field says: the plain hexadecimal, with the alpha's two
    // digits when it is not opaque.
    void show_typed()
    {
        Color const color = shown(rgb_of(m_hsv), m_alpha);
        char text[12];
        std::snprintf(text, sizeof text, color.a == 255 ? "#%02x%02x%02x" : "#%02x%02x%02x%02x", static_cast<unsigned>(color.r), static_cast<unsigned>(color.g),
            static_cast<unsigned>(color.b), static_cast<unsigned>(color.a));
        m_typed = decode_utf8(text);
        m_all = m_focus == Stop::Field;
    }

    // A color typed is taken as soon as it is one: any CSS writes, or
    // hexadecimal digits without the sign.
    void take_typed()
    {
        std::string text;
        for (char32_t const c : m_typed)
            append_utf8(text, c);
        std::string const digits = text;
        if ((digits.size() == 3 || digits.size() == 6) && digits.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
            text = "#" + digits;
        if (!css::parse_color_text_wide(text))
            return;
        std::u32string const typed = m_typed;
        read(text);
        write();
        m_typed = typed;
        m_all = false;
    }

    bool m_has_alpha;
    bool m_wide;
    std::vector<std::string> m_suggestions;
    Hsv m_hsv;
    double m_alpha = 1;
    Stop m_focus = Stop::Square;
    Stop m_held = Stop::None;
    std::size_t m_at = 0;
    std::u32string m_typed;
    bool m_all = false;
    Rect m_square;
    Rect m_hues;
    Rect m_clear;
    Rect m_chip;
    Rect m_field;
    std::vector<Rect> m_chips;
};

// --- Dates and times ------------------------------------------------------------

struct Day {
    int year = 1970;
    int month = 1;
    int day = 1;
};

std::int64_t days_from(Day const& d)
{
    std::int64_t const y = d.month <= 2 ? d.year - 1 : d.year;
    std::int64_t const era = (y >= 0 ? y : y - 399) / 400;
    std::int64_t const of_era = y - era * 400;
    std::int64_t const of_year = (153 * (d.month + (d.month > 2 ? -3 : 9)) + 2) / 5 + d.day - 1;
    return era * 146097 + of_era * 365 + of_era / 4 - of_era / 100 + of_year - 719468;
}

Day day_at(std::int64_t days)
{
    std::int64_t const z = days + 719468;
    std::int64_t const era = (z >= 0 ? z : z - 146096) / 146097;
    std::int64_t const doe = z - era * 146097;
    std::int64_t const yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t const doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    std::int64_t const mp = (5 * doy + 2) / 153;
    int const month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    return { static_cast<int>(yoe + era * 400 + (month <= 2 ? 1 : 0)), month, static_cast<int>(doy - (153 * mp + 2) / 5 + 1) };
}

int weekday_of(std::int64_t days) { return static_cast<int>(((days + 4) % 7 + 7) % 7); } // 0 is Sunday

int days_in(int year, int month)
{
    Day const next = month == 12 ? Day { year + 1, 1, 1 } : Day { year, month + 1, 1 };
    return static_cast<int>(days_from(next) - days_from({ year, month, 1 }));
}

class DatePicker final : public ControlPicker {
public:
    DatePicker(std::string type, std::string value, DatePickerLimits limits, double today)
        : ControlPicker(std::move(value))
        , m_type(std::move(type))
        , m_limits(limits)
        , m_today(static_cast<std::int64_t>(std::floor(today / day_ms)))
    {
        double const at = dom::forms::value_as_number(m_type, m_value);
        m_chosen = !std::isnan(at);
        double const now = m_type == "time" ? today - std::floor(today / day_ms) * day_ms : today;
        if (m_type == "month") {
            Day const day = day_at(m_today);
            double const months = m_chosen ? at : (day.year - 1970) * 12 + day.month - 1;
            m_day = days_from({ 1970 + static_cast<int>(std::floor(months / 12)), static_cast<int>(months - std::floor(months / 12) * 12) + 1, 1 });
        } else {
            double const when = m_chosen ? at : now;
            m_day = static_cast<std::int64_t>(std::floor(when / day_ms));
            m_time = static_cast<int>((when - std::floor(when / day_ms) * day_ms) / 1000);
            if (!m_chosen)
                m_time -= m_time % 60;
        }
        m_focus = has_calendar() ? 0 : 1;
    }

    void press(int x, int y) override
    {
        if (m_earlier.contains(x, y) || m_later.contains(x, y)) {
            turn(m_later.contains(x, y) ? 1 : -1);
            m_focus = 0;
            return;
        }
        if (m_clear.contains(x, y)) {
            m_value.clear();
            m_done = true;
            return;
        }
        if (m_now.contains(x, y)) {
            choose_day(m_today);
            m_done = !has_time();
            return;
        }
        for (Cell const& cell : m_cells) {
            if (!cell.box.contains(x, y) || !allowed(cell.day))
                continue;
            m_focus = 0;
            choose_day(cell.day);
            m_done = !has_time();
            return;
        }
        for (std::size_t c = 0; c < m_columns.size(); ++c) {
            for (auto const& [box, number] : m_columns[c].rows) {
                if (box.contains(x, y)) {
                    m_focus = static_cast<int>(c) + 1;
                    set_part(m_columns[c].part, number);
                    return;
                }
            }
        }
    }
    bool hover(int x, int y) override
    {
        std::optional<std::int64_t> over;
        for (Cell const& cell : m_cells) {
            if (cell.box.contains(x, y) && allowed(cell.day))
                over = cell.day;
        }
        bool const changed = over != m_over;
        m_over = over;
        return changed;
    }
    bool wheel(int x, int y, int notches) override
    {
        for (Column const& column : m_columns) {
            if (column.box.contains(x, y)) {
                step_part(column.part, notches > 0 ? -1 : 1);
                return true;
            }
        }
        if (!has_calendar())
            return false;
        turn(notches > 0 ? -1 : 1);
        return true;
    }

protected:
    std::string name() const override
    {
        return m_type == "month" ? "Month" : m_type == "week" ? "Week" : m_type == "time" ? "Time" : m_type == "date" ? "Date" : "Date and time";
    }

    std::vector<PickerPart> parts() const override
    {
        std::vector<PickerPart> out;
        auto const button = [&out](std::string name, Rect const& box) {
            PickerPart part;
            part.name = std::move(name);
            part.box = box;
            out.push_back(std::move(part));
        };
        if (has_calendar()) {
            Day const shown = day_at(m_day);
            bool const months = m_type == "month";
            bool const weeks = m_type == "week";
            button(months ? "Previous year" : "Previous month", m_earlier);
            button(months ? "Next year" : "Next month", m_later);
            for (std::size_t i = 0; i < m_cells.size(); i += weeks ? 7 : 1) {
                Cell const& cell = m_cells[i];
                Day const day = day_at(cell.day);
                std::string const month(month_long[static_cast<std::size_t>(day.month - 1)]);
                PickerPart part;
                part.kind = PickerPart::Kind::Choice;
                part.group = months ? std::to_string(shown.year)
                                    : std::string(month_long[static_cast<std::size_t>(shown.month - 1)]) + " " + std::to_string(shown.year);
                part.box = cell.box;
                if (weeks) {
                    part.box.width *= 7;
                    std::string const written = dom::forms::date_like_text("week", static_cast<double>(cell.day) * day_ms).value_or(""); // 2026-W53
                    std::size_t const at = written.find("-W");
                    if (at == std::string::npos)
                        continue;
                    std::string const number = written.substr(at + 2);
                    part.name = "Week " + (number.starts_with('0') ? number.substr(1) : number) + ", " + written.substr(0, at);
                } else if (months) {
                    part.name = month + " " + std::to_string(day.year);
                } else {
                    part.name = std::string(js::intl_data::weekday_long[static_cast<std::size_t>(weekday_of(cell.day))]) + ", " + month + " "
                        + std::to_string(day.day) + ", " + std::to_string(day.year);
                }
                bool const here = weeks ? cell.day == monday_of(m_day) : cell.day == m_day;
                part.focused = here && m_focus == 0;
                part.chosen = here && m_chosen;
                part.disabled = !allowed(cell.day);
                out.push_back(std::move(part));
            }
        }
        for (std::size_t c = 0; c < m_columns.size(); ++c) {
            Column const& column = m_columns[c];
            for (auto const& [box, number] : column.rows) {
                PickerPart part;
                part.kind = PickerPart::Kind::Choice;
                part.group = column.part == Part::Hour ? "Hour" : column.part == Part::Minute ? "Minute" : column.part == Part::Second ? "Second" : "AM or PM";
                part.name = part_text(column.part, number);
                part.box = box;
                bool const here = number == part_now(column.part);
                part.focused = here && m_focus == static_cast<int>(c) + 1;
                part.chosen = here && m_chosen;
                out.push_back(std::move(part));
            }
        }
        button("Clear", m_clear);
        if (has_calendar())
            button(m_type == "week" ? "This week" : m_type == "month" ? "This month" : "Today", m_now);
        return out;
    }

    static constexpr int cell_wide = 32;
    static constexpr int cell_tall = 28;
    static constexpr int column_wide = 44;

    bool has_calendar() const { return m_type != "time"; }
    bool has_time() const { return m_type == "time" || m_type == "datetime-local"; }
    bool seconds() const { return m_limits.step > 0 && std::fmod(m_limits.step, 60000) != 0; }
    int columns() const { return seconds() ? 4 : 3; }

    std::pair<int, int> size() const override
    {
        int const calendar = !has_calendar() ? 0 : m_type == "month" ? 3 * 76 : 7 * cell_wide + (m_type == "week" ? cell_wide : 0);
        int const clock = has_time() ? columns() * column_wide + (has_calendar() ? 12 : 0) : 0;
        return { calendar + clock + 24, 12 + 30 + (m_type == "month" ? 4 * 40 : 7 * cell_tall) + 34 + 8 };
    }

    void lay_out() override
    {
        int const left = m_box.x + px(12);
        int const top = m_box.y + px(12);
        m_cells.clear();
        m_columns.clear();
        m_earlier = m_later = Rect {};
        int calendar_wide = 0;
        Day const shown = day_at(m_day);
        if (has_calendar()) {
            calendar_wide = m_type == "month" ? 3 * px(76) : (m_type == "week" ? 8 : 7) * px(cell_wide);
            m_title = Rect { left + px(28), top, calendar_wide - 2 * px(28), px(26) };
            m_earlier = Rect { left, top, px(26), px(26) };
            m_later = Rect { left + calendar_wide - px(26), top, px(26), px(26) };
            int const grid = top + px(30);
            if (m_type == "month") {
                for (int i = 0; i < 12; ++i)
                    m_cells.push_back({ Rect { left + (i % 3) * px(76), grid + (i / 3) * px(40), px(76), px(40) }, days_from({ shown.year, i + 1, 1 }) });
            } else {
                // Weeks begin on Monday where they are counted, and on Sunday
                // on this browser's other calendars.
                std::int64_t const first = days_from({ shown.year, shown.month, 1 });
                int const lead = m_type == "week" ? (weekday_of(first) + 6) % 7 : weekday_of(first);
                int const shift = m_type == "week" ? px(cell_wide) : 0;
                for (int i = 0; i < 42; ++i)
                    m_cells.push_back({ Rect { left + shift + (i % 7) * px(cell_wide), grid + (1 + i / 7) * px(cell_tall), px(cell_wide), px(cell_tall) }, first - lead + i });
            }
        }
        if (has_time()) {
            int x = left + calendar_wide + (has_calendar() ? px(12) : 0);
            int const rows = 8;
            int const tall = px(7 * cell_tall + 30) / rows;
            int const hour = m_time / 3600;
            auto const column = [&](Part part, int count, int now, int by) {
                Column made { part, Rect { x, top, px(column_wide), rows * tall }, {} };
                // The one chosen in the middle, the ones around it going round.
                for (int i = 0; i < std::min(rows, count); ++i) {
                    int const first = count <= rows ? 0 : now / by - rows / 2 + count;
                    int const number = ((first + i) % count) * by;
                    made.rows.push_back({ Rect { x + px(2), top + i * tall, px(column_wide) - 2 * px(2), tall }, number });
                }
                m_columns.push_back(std::move(made));
                x += px(column_wide);
            };
            column(Part::Hour, 12, hour % 12, 1);
            int const by = minute_step();
            column(Part::Minute, 60 / by, m_time / 60 % 60, by);
            if (seconds())
                column(Part::Second, 60, m_time % 60, 1);
            column(Part::Half, 2, hour / 12, 1);
        }
        int const foot = m_box.bottom() - px(36);
        m_clear = Rect { left, foot, px(64), px(28) };
        m_now = Rect { m_box.right() - px(12) - px(84), foot, has_calendar() ? px(84) : 0, px(28) };
    }

    void paint_inside(Bitmap& target) const override
    {
        Day const shown = day_at(m_day);
        if (has_calendar()) {
            std::string const title = (m_type == "month" ? std::string() : std::string(month_long[static_cast<std::size_t>(shown.month - 1)]) + " ") + std::to_string(shown.year);
            draw_centered(target, decode_utf8(title), m_title, m_look.text, true);
            draw_icon(target, Icon::Back, m_earlier, px(14), m_look.text);
            draw_icon(target, Icon::Forward, m_later, px(14), m_look.text);
        }
        if (m_type != "month" && !m_cells.empty()) {
            for (std::size_t i = 0; i < 7; ++i) {
                Rect box = m_cells[i].box;
                box.y -= px(cell_tall);
                draw_centered(target, decode_utf8(js::intl_data::weekday_narrow[static_cast<std::size_t>(weekday_of(m_cells[i].day))]), box, m_look.muted);
            }
        }
        // (Words on the accent are dark or light, whichever can be read on it.)
        Color const on_accent = (299 * m_look.accent.r + 587 * m_look.accent.g + 114 * m_look.accent.b) / 1000 > 140 ? Color::rgb(0x1a, 0x1a, 0x1a) : Color::rgb(0xff, 0xff, 0xff);
        std::int64_t const week = monday_of(m_day);
        for (std::size_t i = 0; i < m_cells.size(); ++i) {
            Cell const& cell = m_cells[i];
            Day const day = day_at(cell.day);
            bool const can = allowed(cell.day);
            bool const here = m_type == "week" ? monday_of(cell.day) == week : cell.day == m_day;
            bool const over = m_over && (m_type == "week" ? monday_of(cell.day) == monday_of(*m_over) : cell.day == *m_over);
            Rect const box { cell.box.x + px(1), cell.box.y + px(1), cell.box.width - 2 * px(1), cell.box.height - 2 * px(1) };
            if (here && m_chosen)
                target.fill_round_rect(box, px(6), m_look.accent);
            else if (over)
                target.fill_round_rect(box, px(6), m_look.highlight);
            if (here && m_focus == 0 && !m_chosen)
                target.fill_round_box(box, px(6), std::max(1, px(1)), m_look.accent, over ? m_look.highlight : m_look.background);
            Color const ink = !can ? m_look.disabled
                : here && m_chosen ? on_accent
                : over             ? m_look.highlight_text
                : m_type != "month" && day.month != shown.month ? m_look.muted
                                                                : m_look.text;
            std::string const words = m_type == "month" ? std::string(month_long[static_cast<std::size_t>(day.month - 1)].substr(0, 3)) : std::to_string(day.day);
            draw_centered(target, decode_utf8(words), box, ink, cell.day == m_today);
            if (m_type == "week" && i % 7 == 0) {
                std::string const written = dom::forms::date_like_text("week", static_cast<double>(cell.day) * day_ms).value_or("");
                Rect number = box;
                number.x -= px(cell_wide);
                draw_centered(target, decode_utf8(written.size() > 2 ? written.substr(written.size() - 2) : written), number, m_look.muted);
            }
        }
        for (std::size_t c = 0; c < m_columns.size(); ++c) {
            Column const& column = m_columns[c];
            for (auto const& [box, number] : column.rows) {
                bool const here = number == part_now(column.part);
                bool const keyed = m_focus == static_cast<int>(c) + 1;
                if (here)
                    target.fill_round_rect(box, px(6), keyed ? m_look.accent : m_look.highlight);
                draw_centered(target, decode_utf8(part_text(column.part, number)), box, !here ? m_look.text : keyed ? on_accent : m_look.highlight_text);
            }
        }
        draw_centered(target, U"Clear", m_clear, m_look.accent);
        if (has_calendar())
            draw_centered(target, m_type == "week" ? U"This week" : m_type == "month" ? U"This month" : U"Today", m_now, m_look.accent);
    }

    void press_key(KeyEvent const& key) override
    {
        if (key.key == Key::Enter) {
            if (!m_chosen && allowed(m_day))
                write();
            m_done = true;
            return;
        }
        if (key.key == Key::Backspace || key.key == Key::Delete) {
            m_value.clear();
            m_done = true;
            return;
        }
        int const stops = (has_calendar() ? 1 : 0) + static_cast<int>(m_columns.size());
        int const first = has_calendar() ? 0 : 1;
        if (key.key == Key::Tab) {
            m_focus = first + (m_focus - first + (key.shift ? stops - 1 : 1)) % stops;
            return;
        }
        if (m_focus > 0) {
            if (key.key == Key::Left || key.key == Key::Right)
                m_focus = std::clamp(m_focus + (key.key == Key::Right ? 1 : -1), first, first + stops - 1);
            else if (key.key == Key::Up || key.key == Key::Down)
                step_part(m_columns[static_cast<std::size_t>(m_focus - 1)].part, key.key == Key::Down ? 1 : -1);
            return;
        }
        std::int64_t to = m_day;
        Day const day = day_at(m_day);
        bool const months = m_type == "month";
        auto const month_from = [&](int by) {
            int const at = day.year * 12 + day.month - 1 + by;
            Day next { at / 12, at % 12 + 1, 1 };
            next.day = std::min(day.day, days_in(next.year, next.month));
            return days_from(next);
        };
        switch (key.key) {
        case Key::Left: to = months ? month_from(-1) : m_day - (m_type == "week" ? 7 : 1); break;
        case Key::Right: to = months ? month_from(1) : m_day + (m_type == "week" ? 7 : 1); break;
        case Key::Up: to = months ? month_from(-3) : m_day - 7; break;
        case Key::Down: to = months ? month_from(3) : m_day + 7; break;
        case Key::PageUp: to = month_from(months || key.shift ? -12 : -1); break;
        case Key::PageDown: to = month_from(months || key.shift ? 12 : 1); break;
        case Key::Home: to = months ? days_from({ day.year, 1, 1 }) : days_from({ day.year, day.month, 1 }); break;
        case Key::End: to = months ? days_from({ day.year, 12, 1 }) : days_from({ day.year, day.month, days_in(day.year, day.month) }); break;
        case Key::Space: break;
        default: return;
        }
        if (allowed(to))
            choose_day(to);
        else if (day_at(to).year >= 1)
            m_day = to;
    }

private:
    static constexpr std::array<std::string_view, 12> month_long { "January", "February", "March", "April", "May", "June", "July", "August",
        "September", "October", "November", "December" };
    enum class Part : std::uint8_t { Hour, Minute, Second, Half };
    struct Cell {
        Rect box;
        std::int64_t day = 0;
    };
    struct Column {
        Part part;
        Rect box;
        std::vector<std::pair<Rect, int>> rows;
    };

    static std::string part_text(Part part, int number)
    {
        if (part == Part::Half)
            return number == 0 ? "AM" : "PM";
        if (part == Part::Hour)
            return std::to_string(number == 0 ? 12 : number);
        return (number < 10 ? "0" : "") + std::to_string(number);
    }

    static std::int64_t monday_of(std::int64_t day) { return day - (weekday_of(day) + 6) % 7; }

    // The minutes the time column shows: all of them, or those the step stops at.
    int minute_step() const
    {
        double const minutes = m_limits.step / 60000;
        if (minutes >= 1 && minutes < 60 && std::fmod(60, minutes) == 0 && std::floor(minutes) == minutes)
            return static_cast<int>(minutes);
        return 1;
    }

    // The number of the control's type a day stands for.
    double number_of(std::int64_t day) const
    {
        if (m_type == "month") {
            Day const at = day_at(day);
            return (at.year - 1970) * 12 + at.month - 1;
        }
        return static_cast<double>(m_type == "week" ? monday_of(day) : day) * day_ms;
    }
    bool allowed(std::int64_t day) const
    {
        if (!has_calendar())
            return true;
        double const from = number_of(day);
        if (from < number_of(days_from({ 1, 1, 1 })) || day_at(day).year > 275760)
            return false;
        // A day whose any moment is within the limits will do for a day and
        // its time.
        double const to = m_type == "datetime-local" ? from + day_ms - 1 : from;
        return (!m_limits.min || to >= *m_limits.min) && (!m_limits.max || from <= *m_limits.max);
    }

    void write()
    {
        m_chosen = true;
        double number = m_type == "time" ? 0 : number_of(m_day);
        if (has_time())
            number += m_time * 1000.0;
        if (m_type == "datetime-local")
            number = std::clamp(number, m_limits.min.value_or(number), m_limits.max.value_or(number));
        m_value = dom::forms::date_like_text(m_type, number).value_or(m_value);
    }
    void choose_day(std::int64_t day)
    {
        if (!allowed(day))
            return;
        m_day = day;
        write();
    }
    void turn(int by)
    {
        Day const day = day_at(m_day);
        int const at = day.year * 12 + day.month - 1 + (m_type == "month" ? 12 * by : by);
        if (at < 12)
            return;
        Day next { at / 12, at % 12 + 1, 1 };
        next.day = std::min(day.day, days_in(next.year, next.month));
        // Only looked at: the value stays until a day is taken.
        m_day = days_from(next);
        m_chosen = dom::forms::value_as_number(m_type, m_value) == number_of(m_day);
    }

    int part_now(Part part) const
    {
        switch (part) {
        case Part::Hour: return m_time / 3600 % 12;
        case Part::Minute: return m_time / 60 % 60;
        case Part::Second: return m_time % 60;
        case Part::Half: return m_time / 3600 / 12;
        }
        return 0;
    }
    void set_part(Part part, int number)
    {
        int const hour = m_time / 3600;
        switch (part) {
        case Part::Hour: m_time += (number - hour % 12) * 3600; break;
        case Part::Minute: m_time += (number - m_time / 60 % 60) * 60; break;
        case Part::Second: m_time += number - m_time % 60; break;
        case Part::Half: m_time += (number - hour / 12) * 12 * 3600; break;
        }
        write();
    }
    void step_part(Part part, int by)
    {
        int const count = part == Part::Hour ? 12 : part == Part::Half ? 2 : 60;
        int const each = part == Part::Minute ? minute_step() : 1;
        set_part(part, ((part_now(part) + by * each) % count + count) % count);
    }

    std::string m_type;
    DatePickerLimits m_limits;
    std::int64_t m_today = 0;
    std::int64_t m_day = 0; // the day the keyboard is on, in days since 1970
    int m_time = 0; // in seconds of the day
    bool m_chosen = false; // the control has a value, and it is this day's
    int m_focus = 0; // 0 the calendar, then the time's columns
    std::optional<std::int64_t> m_over;
    std::vector<Cell> m_cells;
    std::vector<Column> m_columns;
    Rect m_title;
    Rect m_earlier;
    Rect m_later;
    Rect m_clear;
    Rect m_now;
};

}

std::unique_ptr<ControlPicker> make_color_picker(std::string value, bool alpha, bool display_p3, std::vector<std::string> suggestions)
{
    return std::make_unique<ColorPicker>(std::move(value), alpha, display_p3, std::move(suggestions));
}

std::unique_ptr<ControlPicker> make_date_picker(std::string type, std::string value, DatePickerLimits limits, double today)
{
    return std::make_unique<DatePicker>(std::move(type), std::move(value), limits, today);
}

}
