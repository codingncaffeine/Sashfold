#pragma once

// What a color well and the date and time fields open to choose from: a
// panel hung from the control, in the browser's own look, that works with
// the mouse and with the keyboard alone.
//
// A picker holds the value as the control writes it. The window places it,
// hands it the pointer and the keys, and after each asks whether the value
// has moved and whether the reader is done.

#include "core/Bitmap.h"
#include "platform/Input.h"
#include "ui/BuiltinChooser.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// One thing in a picker, as a reader of the screen is told of it.
struct PickerPart {
    enum class Kind : std::uint8_t { Button, Slider, Field, Choice } kind = Kind::Button;
    std::string group; // what a choice is one of
    std::string name;
    std::string key; // what tells it from others of its name; empty: the name does
    std::string value;
    Rect box;
    std::optional<double> now; // a slider's place, from 0 to `most`
    double most = 0;
    bool focused = false;
    bool chosen = false;
    bool disabled = false;

    bool operator==(PickerPart const&) const = default;
};
struct PickerTold {
    std::string name;
    Rect box;
    std::vector<PickerPart> parts;

    bool operator==(PickerTold const&) const = default;
};

class ControlPicker {
public:
    virtual ~ControlPicker() = default;

    // Placed under `control`, or over it where there is more room, inside
    // `area` (device px); laid out again when either has moved.
    void place(Rect const& control, Rect const& area, ChooserLook const& look);
    void paint(Bitmap& target) const;
    // Over itself, where it was painted before and nothing lies under it
    // that shows: without its shadow, which is there already.
    void paint_again(Bitmap& target) const;
    Rect bounds() const { return m_box; }

    virtual void press(int x, int y) = 0;
    virtual void drag(int, int) { }
    virtual void release() { }
    // Where the pointer is, for what lights under it: true to draw again.
    virtual bool hover(int, int) { return false; }
    virtual bool wheel(int, int, int) { return false; }
    // Every key is the picker's while it is open.
    void key(platform::KeyEvent const& key);
    virtual void text(char32_t) { }

    std::string const& value() const { return m_value; }
    // The reader is done: with the value as it is, or having let it go.
    bool done() const { return m_done; }
    // What a reader of the screen is told: what it is, and what is in it.
    PickerTold told() const { return { name(), m_box, parts() }; }

protected:
    explicit ControlPicker(std::string value)
        : m_value(value)
        , m_first_value(std::move(value))
    {
    }
    // The panel's size in CSS px, and what is in it laid out from its corner.
    virtual std::pair<int, int> size() const = 0;
    virtual void lay_out() = 0;
    virtual void paint_inside(Bitmap& target) const = 0;
    virtual void press_key(platform::KeyEvent const& key) = 0;
    virtual std::string name() const = 0;
    virtual std::vector<PickerPart> parts() const = 0;

    int px(float css) const;
    float text_size() const { return m_look.font_size * m_look.scale; }
    void draw_centered(Bitmap& target, std::u32string_view text, Rect const& box, Color color, bool bold = false) const;

    std::string m_value;
    std::string m_first_value;
    bool m_done = false;
    Rect m_box;
    ChooserLook m_look;
};

// A color: a square of the shades of one hue, the hues beside it, how clear
// it is where the control takes that, the value to type, and the colors the
// control's data list suggests.
std::unique_ptr<ControlPicker> make_color_picker(std::string value, bool alpha, bool display_p3, std::vector<std::string> suggestions);

// A date, a month, a week, a time, or a date and a time: `type` is the
// input's, `min` and `max` its limits as numbers of that type, `step` in the
// same unit (milliseconds for the times), and `today` the reader's own time
// now as a datetime-local number.
struct DatePickerLimits {
    std::optional<double> min;
    std::optional<double> max;
    double step = 0;
};
std::unique_ptr<ControlPicker> make_date_picker(std::string type, std::string value, DatePickerLimits limits, double today);

}
