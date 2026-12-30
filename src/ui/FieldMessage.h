#pragma once

// What is wrong with a field that a form refused, told beside the field: a
// small box with a point toward it, over the page and over nothing else. It
// takes no input. The page it belongs to says when it is there and what it
// says; the window lays it out where the field is and draws it.

#include "core/Bitmap.h"
#include "ui/BuiltinChooser.h"

#include <string>

namespace sashfold::ui {

struct FieldMessage {
    std::string text;
    Rect field; // the field's box

    bool operator==(FieldMessage const&) const = default;
};

// Where the box goes for a field inside `area`: under it, or over it where
// there is more room. Nothing when the field is scrolled out of the area.
Rect field_message_box(FieldMessage const& message, Rect const& area, ChooserLook const& look);
void paint_field_message(Bitmap& target, FieldMessage const& message, Rect const& area, ChooserLook const& look);

}
