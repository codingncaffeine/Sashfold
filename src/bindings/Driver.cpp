#include "bindings/Driver.h"

#include "bindings/Internal.h"
#include "core/Json.h"
#include "core/Unicode.h"
#include "dom/Forms.h"
#include "js/Strings.h"
#include "ui/FieldEdit.h"

#include <algorithm>
#include <cmath>

namespace sashfold::bindings {

namespace {

// --- The keys ----------------------------------------------------------------------

// A key as its events name it (UI Events §3.7, the code and key values; the
// legacy keyCode as both engines give it on a US keyboard).
struct KeyInfo {
    std::string key;
    std::string code;
    int key_code = 0;
    int location = 0; // DOM_KEY_LOCATION_*: 1 left, 2 right, 3 the numeric pad
    bool text = false; // a key that types its character
    char modifier = 0; // 's' Shift, 'c' Control, 'a' Alt, 'm' Meta
};

struct NamedKey {
    char32_t value;
    char const* key;
    char const* code;
    int key_code;
    int location;
    char modifier;
};

// WebDriver's normalized key values (§15.4.2): the private-use code points
// a test sends for the keys that type nothing.
constexpr NamedKey named_keys[] = {
    { 0xE000, "Unidentified", "", 0, 0, 0 },
    { 0xE001, "Cancel", "", 3, 0, 0 },
    { 0xE002, "Help", "Help", 6, 0, 0 },
    { 0xE003, "Backspace", "Backspace", 8, 0, 0 },
    { 0xE004, "Tab", "Tab", 9, 0, 0 },
    { 0xE005, "Clear", "", 12, 0, 0 },
    { 0xE006, "Enter", "Enter", 13, 0, 0 },
    { 0xE007, "Enter", "NumpadEnter", 13, 3, 0 },
    { 0xE008, "Shift", "ShiftLeft", 16, 1, 's' },
    { 0xE009, "Control", "ControlLeft", 17, 1, 'c' },
    { 0xE00A, "Alt", "AltLeft", 18, 1, 'a' },
    { 0xE00B, "Pause", "Pause", 19, 0, 0 },
    { 0xE00C, "Escape", "Escape", 27, 0, 0 },
    { 0xE00D, " ", "Space", 32, 0, 0 },
    { 0xE00E, "PageUp", "PageUp", 33, 0, 0 },
    { 0xE00F, "PageDown", "PageDown", 34, 0, 0 },
    { 0xE010, "End", "End", 35, 0, 0 },
    { 0xE011, "Home", "Home", 36, 0, 0 },
    { 0xE012, "ArrowLeft", "ArrowLeft", 37, 0, 0 },
    { 0xE013, "ArrowUp", "ArrowUp", 38, 0, 0 },
    { 0xE014, "ArrowRight", "ArrowRight", 39, 0, 0 },
    { 0xE015, "ArrowDown", "ArrowDown", 40, 0, 0 },
    { 0xE016, "Insert", "Insert", 45, 0, 0 },
    { 0xE017, "Delete", "Delete", 46, 0, 0 },
    { 0xE018, ";", "Semicolon", 186, 0, 0 },
    { 0xE019, "=", "Equal", 187, 0, 0 },
    { 0xE01A, "0", "Numpad0", 96, 3, 0 },
    { 0xE01B, "1", "Numpad1", 97, 3, 0 },
    { 0xE01C, "2", "Numpad2", 98, 3, 0 },
    { 0xE01D, "3", "Numpad3", 99, 3, 0 },
    { 0xE01E, "4", "Numpad4", 100, 3, 0 },
    { 0xE01F, "5", "Numpad5", 101, 3, 0 },
    { 0xE020, "6", "Numpad6", 102, 3, 0 },
    { 0xE021, "7", "Numpad7", 103, 3, 0 },
    { 0xE022, "8", "Numpad8", 104, 3, 0 },
    { 0xE023, "9", "Numpad9", 105, 3, 0 },
    { 0xE024, "*", "NumpadMultiply", 106, 3, 0 },
    { 0xE025, "+", "NumpadAdd", 107, 3, 0 },
    { 0xE026, ",", "NumpadComma", 188, 3, 0 },
    { 0xE027, "-", "NumpadSubtract", 109, 3, 0 },
    { 0xE028, ".", "NumpadDecimal", 110, 3, 0 },
    { 0xE029, "/", "NumpadDivide", 111, 3, 0 },
    { 0xE031, "F1", "F1", 112, 0, 0 },
    { 0xE032, "F2", "F2", 113, 0, 0 },
    { 0xE033, "F3", "F3", 114, 0, 0 },
    { 0xE034, "F4", "F4", 115, 0, 0 },
    { 0xE035, "F5", "F5", 116, 0, 0 },
    { 0xE036, "F6", "F6", 117, 0, 0 },
    { 0xE037, "F7", "F7", 118, 0, 0 },
    { 0xE038, "F8", "F8", 119, 0, 0 },
    { 0xE039, "F9", "F9", 120, 0, 0 },
    { 0xE03A, "F10", "F10", 121, 0, 0 },
    { 0xE03B, "F11", "F11", 122, 0, 0 },
    { 0xE03C, "F12", "F12", 123, 0, 0 },
    { 0xE03D, "Meta", "MetaLeft", 91, 1, 'm' },
    { 0xE040, "ZenkakuHankaku", "", 0, 0, 0 },
    { 0xE050, "Shift", "ShiftRight", 16, 2, 's' },
    { 0xE051, "Control", "ControlRight", 17, 2, 'c' },
    { 0xE052, "Alt", "AltRight", 18, 2, 'a' },
    { 0xE053, "Meta", "MetaRight", 92, 2, 'm' },
    { 0xE054, "PageUp", "Numpad9", 33, 3, 0 },
    { 0xE055, "PageDown", "Numpad3", 34, 3, 0 },
    { 0xE056, "End", "Numpad1", 35, 3, 0 },
    { 0xE057, "Home", "Numpad7", 36, 3, 0 },
    { 0xE058, "ArrowLeft", "Numpad4", 37, 3, 0 },
    { 0xE059, "ArrowUp", "Numpad8", 38, 3, 0 },
    { 0xE05A, "ArrowRight", "Numpad6", 39, 3, 0 },
    { 0xE05B, "ArrowDown", "Numpad2", 40, 3, 0 },
    { 0xE05C, "Insert", "Numpad0", 45, 3, 0 },
    { 0xE05D, "Delete", "NumpadDecimal", 46, 3, 0 },
};

// The punctuation of a US keyboard: the two characters of each key, its
// code and its keyCode.
struct PunctuationKey {
    char plain;
    char shifted;
    char const* code;
    int key_code;
};

constexpr PunctuationKey punctuation_keys[] = {
    { '`', '~', "Backquote", 192 },
    { '-', '_', "Minus", 189 },
    { '=', '+', "Equal", 187 },
    { '[', '{', "BracketLeft", 219 },
    { ']', '}', "BracketRight", 221 },
    { '\\', '|', "Backslash", 220 },
    { ';', ':', "Semicolon", 186 },
    { '\'', '"', "Quote", 222 },
    { ',', '<', "Comma", 188 },
    { '.', '>', "Period", 190 },
    { '/', '?', "Slash", 191 },
};

KeyInfo key_info(char32_t value)
{
    KeyInfo info;
    for (NamedKey const& named : named_keys) {
        if (named.value != value)
            continue;
        info.key = named.key;
        info.code = named.code;
        info.key_code = named.key_code;
        info.location = named.location;
        info.modifier = named.modifier;
        // The keys of the list that type a character: the space, and the
        // numeric pad's digits and signs.
        info.text = info.key.size() == 1;
        return info;
    }
    // Another of the private-use keys names nothing this driver presses.
    if (value >= 0xE000 && value <= 0xF8FF) {
        info.key = "Unidentified";
        return info;
    }
    append_utf8(info.key, value);
    info.text = true;
    if (value == U'\n' || value == U'\r') {
        info.key = "Enter";
        info.code = "Enter";
        info.key_code = 13;
        info.text = false;
        return info;
    }
    if (value == U'\t') {
        info.key = "Tab";
        info.code = "Tab";
        info.key_code = 9;
        info.text = false;
        return info;
    }
    if (value == U' ') {
        info.code = "Space";
        info.key_code = 32;
        return info;
    }
    if (value >= 0x80)
        return info;
    char const c = static_cast<char>(value);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        char const upper = static_cast<char>(c >= 'a' ? c - 32 : c);
        info.code = std::string("Key") + upper;
        info.key_code = upper;
        return info;
    }
    if (c >= '0' && c <= '9') {
        info.code = std::string("Digit") + c;
        info.key_code = c;
        return info;
    }
    constexpr std::string_view shifted_digits = ")!@#$%^&*(";
    if (std::size_t const digit = shifted_digits.find(c); digit != std::string_view::npos) {
        info.code = std::string("Digit") + static_cast<char>('0' + digit);
        info.key_code = static_cast<int>('0' + digit);
        return info;
    }
    for (PunctuationKey const& key : punctuation_keys) {
        if (key.plain == c || key.shifted == c) {
            info.code = key.code;
            info.key_code = key.key_code;
            return info;
        }
    }
    return info;
}

// --- A sequence of actions ---------------------------------------------------------

struct Action {
    enum class Kind { Pause, Focus, KeyDown, KeyUp, PointerMove, PointerDown, PointerUp, Scroll };
    Kind kind = Kind::Pause;
    char32_t key = 0;
    double x = 0;
    double y = 0;
    // What x and y are counted from: the viewport, where the pointer is, or
    // the middle of an element the page named.
    enum class Origin { Viewport, Pointer, Element };
    Origin origin = Origin::Viewport;
    int element = -1;
    int button = 0;
    double delta_x = 0;
    double delta_y = 0;
    double duration = 0; // ms
};

struct Sequence {
    std::string id;
    dom::Document const* document = nullptr; // whose viewport its places are in; the page's when null
    std::vector<std::vector<Action>> ticks;
    std::size_t next = 0;
};

double number_of(JsonValue const& object, std::string_view name, double otherwise = 0)
{
    JsonValue const* const value = object.get(name);
    return value && value->is_number() ? value->as_number() : otherwise;
}

std::string json_quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (static_cast<unsigned char>(c) < 0x20) {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out + "\"";
}

std::string utf8_of(std::u32string_view text)
{
    std::string out;
    for (char32_t const c : text)
        append_utf8(out, c);
    return out;
}

// An element a caret does not go into: a line break, a picture, a field.
bool is_atomic_or_break(dom::Node const& node)
{
    if (!node.is_element())
        return true;
    auto const& element = static_cast<dom::Element const&>(node);
    for (std::string_view const name : { "br", "img", "hr", "input", "textarea", "select", "button", "video", "audio", "canvas", "iframe", "object", "embed" }) {
        if (element.is_html(name))
            return true;
    }
    return !dom::forms::editing_host_editable(element);
}

dom::Element* body_of(dom::Document& document)
{
    dom::Element* root = nullptr;
    for (dom::Node* child : document.children()) {
        if (child->is_element())
            root = static_cast<dom::Element*>(child);
    }
    if (!root)
        return nullptr;
    for (dom::Node* child : root->children()) {
        if (child->is_element() && static_cast<dom::Element*>(child)->is_html("body"))
            return static_cast<dom::Element*>(child);
    }
    return root;
}

}

// --- The driver ------------------------------------------------------------------------

struct InputDriver::Impl {
    Realm& realm;
    Host host;
    std::deque<Sequence> waiting;
    // The elements a sequence names as origins, by "<sequence>:<index>". The
    // page keeps them alive until the sequence's promise is settled.
    std::unordered_map<std::string, dom::Node*> elements;
    // The keys held down, in the order pressed, and the modifiers among them.
    std::vector<char32_t> held;
    // Keys whose keydown a listener canceled: what their release does is skipped too.
    std::vector<char32_t> canceled;
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool meta = false;
    // The pointer: where it is in the viewport and the buttons held.
    float pointer_x = 0;
    float pointer_y = 0;
    int buttons = 0;
    // The document whose viewport that is: the page's when null, or that of
    // the element an action names, in a frame or in another window.
    dom::Document const* pointer_document = nullptr;
    dom::Document const* over_document = nullptr; // that of the element under the pointer
    dom::Document const* pressed_document = nullptr; // where a button that is held went down

    // What is under the pointer, in whichever frame, and the pointer's place
    // in that frame's own viewport.
    struct Hit {
        Realm::Internals* in;
        dom::Element* element = nullptr;
        float x = 0;
        float y = 0;
    };
    // What Ctrl+C and Ctrl+X put away and Ctrl+V brings back: the run's own
    // clipboard, never the desktop's.
    ClipboardItems clipboard;

    Impl(Realm& r, Host h)
        : realm(r)
        , host(std::move(h))
    {
    }

    Realm::Internals& top() { return realm.internals(); }

    // The realm of the document an element is in: the page's, or a frame's.
    Realm& realm_of(dom::Node const& node)
    {
        Realm::Internals* const owner = top().realm_of(node.document());
        return owner ? owner->realm : realm;
    }

    // --- Keys ---

    void refresh_modifiers()
    {
        shift = ctrl = alt = meta = false;
        for (char32_t const key : held) {
            switch (key_info(key).modifier) {
            case 's': shift = true; break;
            case 'c': ctrl = true; break;
            case 'a': alt = true; break;
            case 'm': meta = true; break;
            default: break;
            }
        }
    }

    KeyInit init_for(KeyInfo const& info, bool repeat) const
    {
        KeyInit init;
        init.key = info.key;
        init.code = info.code;
        init.key_code = info.key_code;
        init.location = info.location;
        init.shift = shift;
        init.ctrl = ctrl;
        init.alt = alt;
        init.meta = meta;
        init.repeat = repeat;
        return init;
    }

    // Where a key goes: the focused element of the page or of a frame, else
    // the body.
    dom::Element* key_target()
    {
        // (An element of a frame that has since been taken away is in no
        // realm's document: the focus is then nowhere.)
        if (dom::Element const* const focused = realm.focused_in_tree();
            focused && focused->is_connected() && (&focused->document() == top().document || top().realm_of(focused->document())))
            return const_cast<dom::Element*>(focused);
        return top().document ? body_of(*top().document) : nullptr;
    }

    bool send_key(std::string_view type, KeyInit const& init)
    {
        dom::Element* const target = key_target();
        if (!target)
            return realm.dispatch_key_event(nullptr, type, init);
        return realm_of(*target).dispatch_key_event(target, type, init);
    }

    void key_down(char32_t value)
    {
        KeyInfo info = key_info(value);
        bool const repeat = std::find(held.begin(), held.end(), value) != held.end();
        if (!repeat)
            held.push_back(value);
        refresh_modifiers();
        // A letter with Shift held is the capital, as a keyboard gives it.
        if (shift && info.text && info.key.size() == 1 && info.key[0] >= 'a' && info.key[0] <= 'z')
            info.key[0] = static_cast<char>(info.key[0] - 32);
        KeyInit const init = init_for(info, repeat);
        if (!send_key("keydown", init)) {
            // What the key's release would do is the page's as well.
            canceled.push_back(value);
            return;
        }
        // keypress for a key that gives a character, Enter among them, as
        // both engines still send it; not with Control or Meta held.
        if ((info.text || info.key == "Enter") && !ctrl && !meta && !alt) {
            if (!send_key("keypress", init))
                return;
        }
        if (info.modifier == 0)
            key_default(info, init);
    }

    void key_up(char32_t value)
    {
        KeyInfo info = key_info(value);
        if (shift && info.text && info.key.size() == 1 && info.key[0] >= 'a' && info.key[0] <= 'z')
            info.key[0] = static_cast<char>(info.key[0] - 32);
        std::erase(held, value);
        bool const was_canceled = std::erase(canceled, value) > 0;
        // The event of a modifier's release no longer says the modifier is held.
        refresh_modifiers();
        KeyInit const init = init_for(info, false);
        if (!send_key("keyup", init) || was_canceled)
            return;
        // Space presses a button, a check box or a radio button on its
        // release (both engines).
        if (info.key == " " && !alt && !ctrl && !meta) {
            dom::Element* const target = key_target();
            if (target && keyboard_activates(*target, " "))
                realm_of(*target).keyboard_click(*target, init);
        }
    }

    // What a key does when no listener canceled its keydown.
    void key_default(KeyInfo const& info, KeyInit const& init)
    {
        if (info.key == "Tab") {
            if (!ctrl && !alt && !meta)
                realm.sequential_focus(shift);
            return;
        }
        dom::Element* const target = key_target();
        if (info.key == "Escape" && ((target && realm_of(*target).close_requested()) || realm.close_requested()))
            return;
        if (!target)
            return;
        Realm& at = realm_of(*target);
        if (at.text_control(*target)) {
            if (field_key(at, *target, info))
                return;
        } else if (dom::Element* const editing = at.editing_host(*target)) {
            if (editing_key(at, *editing, info))
                return;
        }
        if (scrolling_key(info, *target))
            return;
        if (info.key == "Enter" && !alt && keyboard_activates(*target, "Enter"))
            at.keyboard_click(*target, init);
    }

    // A key while an editing host has the focus; true when it took it.
    bool editing_key(Realm& at, dom::Element& editing, KeyInfo const& info)
    {
        if (alt || meta)
            return false;
        if (ctrl && info.text && info.key.size() == 1) {
            switch (info.key[0] | 0x20) {
            case 'a':
                at.set_selection(editing, 0, editing, static_cast<std::uint32_t>(editing.children().size()));
                return true;
            case 'b': return at.edit("formatBold");
            case 'i': return at.edit("formatItalic");
            case 'u': return at.edit("formatUnderline");
            case 'z': return at.edit(shift ? "historyRedo" : "historyUndo");
            case 'y': return at.edit("historyRedo");
            case 'c':
            case 'x': {
                bool const cut = (info.key[0] | 0x20) == 'x';
                Realm::ClipboardOutcome const outcome = at.clipboard_event(cut ? "cut" : "copy");
                if (outcome.cancelled) {
                    if (outcome.items)
                        clipboard = *outcome.items;
                    return true;
                }
                ClipboardItems taken;
                taken.text = at.selection_text();
                taken.html = at.selection_markup();
                if (taken.text.empty() && taken.html.empty())
                    return true;
                clipboard = std::move(taken);
                if (cut)
                    at.edit("deleteByCut");
                return true;
            }
            case 'v': {
                if (clipboard.text.empty() && clipboard.html.empty())
                    return true;
                if (at.clipboard_event("paste", &clipboard).cancelled)
                    return true;
                ClipboardItems pasted = clipboard;
                // Ctrl+Shift+V pastes the text alone, as in every browser.
                if (shift)
                    pasted.html.clear();
                at.paste_into_editing_host(pasted);
                return true;
            }
            default: return false;
            }
        }
        // (A selection is what goes, whatever the unit the key deletes by.)
        std::optional<Realm::SelectionPoints> const selected = at.selection();
        bool const words = ctrl && !(selected && (selected->anchor != selected->focus || selected->anchor_offset != selected->focus_offset));
        if (info.key == "Backspace")
            return at.edit(words ? "deleteWordBackward" : "deleteContentBackward");
        if (info.key == "Delete")
            return at.edit(words ? "deleteWordForward" : "deleteContentForward");
        if (info.key == "Enter")
            return at.edit(shift ? "insertLineBreak" : "insertParagraph");
        if (info.key == "ArrowLeft" || info.key == "ArrowRight") {
            at.move_selection(shift, info.key == "ArrowRight", ctrl, &editing);
            return true;
        }
        if (info.text && !ctrl)
            return at.edit("insertText", info.key);
        return false;
    }

    // A key in a text control; true when it took it.
    bool field_key(Realm& at, dom::Element& control, KeyInfo const& info)
    {
        namespace field = ui::field_edit;
        if (alt || meta)
            return false;
        std::optional<Realm::TextControl> const state = at.text_control(control);
        if (!state)
            return false;
        std::u32string const& text = state->text;
        dom::forms::TextSelection const selection = state->selection;
        std::size_t const focus = selection.focus();
        bool const textarea = control.is_html("textarea");
        std::string const type = textarea ? std::string("textarea") : dom::forms::input_type(control);
        // A password's words are not shown: a word move goes to its ends.
        bool const words = ctrl && type != "password";
        auto const move = [&](std::size_t to) {
            at.select_in_text_control(control, field::moved(selection, to, shift));
            return true;
        };
        auto const insert = [&](std::u32string with, std::string_view input_type) {
            if (!textarea) {
                // A single-line field takes line breaks as spaces.
                std::u32string flat;
                for (std::size_t i = 0; i < with.size(); ++i) {
                    if (with[i] == U'\r' && i + 1 < with.size() && with[i + 1] == U'\n')
                        continue;
                    flat += with[i] == U'\n' || with[i] == U'\r' ? U' ' : with[i];
                }
                with = std::move(flat);
            } else {
                std::erase(with, U'\r');
            }
            at.edit_text_control(control, input_type, selection.start, selection.end, std::move(with));
            return true;
        };
        if (ctrl && info.text && info.key.size() == 1) {
            switch (info.key[0] | 0x20) {
            case 'a': {
                dom::forms::TextSelection all;
                all.end = text.size();
                at.select_in_text_control(control, all);
                return true;
            }
            case 'c':
            case 'x': {
                bool const cut = (info.key[0] | 0x20) == 'x';
                Realm::ClipboardOutcome const outcome = at.clipboard_event(cut ? "cut" : "copy");
                if (outcome.cancelled) {
                    if (outcome.items)
                        clipboard = *outcome.items;
                    return true;
                }
                if (selection.collapsed() || type == "password")
                    return true;
                clipboard = ClipboardItems { utf8_of(std::u32string_view(text).substr(selection.start, selection.end - selection.start)), {} };
                if (cut)
                    at.edit_text_control(control, "deleteByCut", selection.start, selection.end, {});
                return true;
            }
            case 'v': {
                if (clipboard.text.empty())
                    return true;
                if (at.clipboard_event("paste", &clipboard).cancelled)
                    return true;
                return insert(decode_utf8(clipboard.text, true), "insertFromPaste");
            }
            default: return false;
            }
        }
        if (info.key == "ArrowLeft") {
            if (!shift && !selection.collapsed())
                return move(selection.start);
            return move(words ? field::previous_word_start(text, focus) : ctrl ? 0 : field::previous_character(text, focus));
        }
        if (info.key == "ArrowRight") {
            if (!shift && !selection.collapsed())
                return move(selection.end);
            return move(words ? field::next_word_end(text, focus) : ctrl ? text.size() : field::next_character(text, focus));
        }
        if (info.key == "ArrowUp" || info.key == "ArrowDown") {
            // A number steps by its step; another field's caret goes to an end
            // (a textarea's lines are the window's to know).
            if (type == "number") {
                at.step_number_control(control, info.key == "ArrowUp" ? 1 : -1);
                return true;
            }
            return move(info.key == "ArrowUp" ? 0 : text.size());
        }
        if (info.key == "Home" || info.key == "End") {
            std::pair<std::size_t, std::size_t> const line = textarea && !ctrl ? field::line_at(text, focus) : std::pair<std::size_t, std::size_t> { 0, text.size() };
            return move(info.key == "Home" ? line.first : line.second);
        }
        if (info.key == "Backspace") {
            if (!selection.collapsed()) {
                at.edit_text_control(control, "deleteContentBackward", selection.start, selection.end, {});
                return true;
            }
            std::size_t const from = words ? field::previous_word_start(text, focus) : ctrl ? 0 : field::previous_character(text, focus);
            at.edit_text_control(control, ctrl ? "deleteWordBackward" : "deleteContentBackward", from, focus, {});
            return true;
        }
        if (info.key == "Delete") {
            if (!selection.collapsed()) {
                at.edit_text_control(control, "deleteContentForward", selection.start, selection.end, {});
                return true;
            }
            std::size_t const to = words ? field::next_word_end(text, focus) : ctrl ? text.size() : field::next_character(text, focus);
            at.edit_text_control(control, ctrl ? "deleteWordForward" : "deleteContentForward", focus, to, {});
            return true;
        }
        if (info.key == "Enter") {
            if (textarea) {
                at.edit_text_control(control, "insertLineBreak", selection.start, selection.end, U"\n");
                return true;
            }
            // Enter commits what was typed; the form's implicit submission
            // follows (HTML §4.10.21.2).
            at.commit_text_control();
            if (control.is_connected())
                at.implicit_submission(control);
            return true;
        }
        if (info.text && !ctrl)
            return insert(decode_utf8(info.key, true), "insertText");
        return false;
    }

    // --- The pointer ---

    MouseInit mouse_init(Hit const& hit, int button) const
    {
        MouseInit init;
        init.client_x = static_cast<int>(std::lround(hit.x));
        init.client_y = static_cast<int>(std::lround(hit.y));
        init.button = button;
        init.buttons = buttons;
        init.shift = shift;
        init.ctrl = ctrl;
        init.alt = alt;
        init.meta = meta;
        return init;
    }

    // The window a document is shown in, if one still shows it.
    Realm::Internals* window_of(dom::Document const* document)
    {
        return document ? top().realm_of(*document) : nullptr;
    }

    // Where the content of a container starts, in its document's viewport.
    static std::optional<LayoutBox> content_of(Realm::Internals& in, dom::Element const& container)
    {
        std::optional<LayoutBox> box = in.hooks.layout_box ? in.hooks.layout_box(container) : std::nullopt;
        if (!box)
            return std::nullopt;
        if (in.hooks.scroll_position && in.document) {
            std::pair<int, int> const scrolled = in.hooks.scroll_position(*in.document);
            box->x -= static_cast<float>(scrolled.first);
            box->y -= static_cast<float>(scrolled.second);
        }
        if (css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(container) : nullptr) {
            float const scale = in.hooks.device_scale > 0 ? in.hooks.device_scale : 1.0f;
            auto const px = [](css::LengthPercent const& length) { return length.kind == css::LengthPercent::Kind::Px ? length.value : 0.0f; };
            float const left = (style->border_left.width + px(style->padding_left)) / scale;
            float const up = (style->border_top.width + px(style->padding_top)) / scale;
            box->x += left;
            box->y += up;
            box->width -= left + (style->border_right.width + px(style->padding_right)) / scale;
            box->height -= up + (style->border_bottom.width + px(style->padding_bottom)) / scale;
        }
        return box;
    }

    // Where a frame's viewport starts in the outermost one around it.
    static std::pair<float, float> start_of(Realm::Internals const& window)
    {
        std::pair<float, float> at { 0.0f, 0.0f };
        for (Realm::Internals const* in = &window; in->parent_realm != nullptr && in->holder != nullptr; in = in->holder) {
            if (std::optional<LayoutBox> const box = content_of(*in->holder, *in->frame_element)) {
                at.first += box->x;
                at.second += box->y;
            }
        }
        return at;
    }

    Hit under_pointer()
    {
        Realm::Internals* const named = window_of(pointer_document);
        Hit hit { named ? named : &top(), nullptr, pointer_x, pointer_y };
        while (hit.in->hooks.element_from_point) {
            hit.element = const_cast<dom::Element*>(hit.in->hooks.element_from_point(hit.x, hit.y));
            Realm* const shown = hit.element ? hit.in->realm.frame_realm(*hit.element) : nullptr;
            if (!shown || !shown->internals().hooks.element_from_point)
                break;
            std::optional<LayoutBox> const box = content_of(*hit.in, *hit.element);
            if (!box || hit.x < box->x || hit.y < box->y || hit.x >= box->x + box->width || hit.y >= box->y + box->height)
                break;
            hit = Hit { &shown->internals(), nullptr, hit.x - box->x, hit.y - box->y };
        }
        return hit;
    }

    // While a button is held the pointer is the document's it went down in,
    // wherever it goes: it is at the root there past the document's edges.
    Hit held_or(Hit hit)
    {
        Realm::Internals* const pressed = buttons != 0 ? window_of(pressed_document) : nullptr;
        if (!pressed || pressed == hit.in)
            return hit;
        std::pair<float, float> const from = start_of(*hit.in), to = start_of(*pressed);
        return Hit { pressed, pressed->realm.document_root(), hit.x + from.first - to.first, hit.y + from.second - to.second };
    }

    std::optional<std::pair<dom::Node*, std::uint32_t>> caret_at(Hit const& hit, dom::Node const* within)
    {
        if (hit.in == &top())
            return host.caret_at ? host.caret_at(hit.x, hit.y, within) : std::nullopt;
        if (hit.in->holder != nullptr) {
            for (ChildFrame const& listed : hit.in->holder->child_frames) {
                if (listed.container == hit.in->frame_element && listed.geometry)
                    return listed.geometry->caret_at(hit.x, hit.y, within);
            }
        }
        return std::nullopt;
    }

    // The middle of an element's box in the viewport (WebDriver's in-view
    // center point), nothing for one with no box.
    std::optional<std::pair<float, float>> middle_of(dom::Node& node)
    {
        Realm::Internals& in = realm_of(node).internals();
        if (!node.is_element() || !in.hooks.layout_box)
            return std::nullopt;
        std::optional<LayoutBox> const box = in.hooks.layout_box(static_cast<dom::Element&>(node));
        if (!box)
            return std::nullopt;
        float x = box->x, y = box->y, width = box->width, height = box->height;
        if (box->seen) {
            x = (*box->seen)[0];
            y = (*box->seen)[1];
            width = (*box->seen)[2];
            height = (*box->seen)[3];
        }
        float scroll_x = 0, scroll_y = 0;
        if (in.hooks.scroll_position && in.document) {
            std::pair<int, int> const scrolled = in.hooks.scroll_position(*in.document);
            scroll_x = static_cast<float>(scrolled.first);
            scroll_y = static_cast<float>(scrolled.second);
        }
        return std::pair<float, float> { x + width / 2 - scroll_x, y + height / 2 - scroll_y };
    }

    void pointer_move(Sequence const& sequence, Action const& action)
    {
        float x = static_cast<float>(action.x);
        float y = static_cast<float>(action.y);
        if (action.origin == Action::Origin::Pointer) {
            x += pointer_x;
            y += pointer_y;
        } else if (action.origin != Action::Origin::Element) {
            pointer_document = sequence.document;
        } else if (action.origin == Action::Origin::Element) {
            auto const named = elements.find(sequence.id + ":" + std::to_string(action.element));
            if (named == elements.end() || !named->second->is_connected())
                return;
            pointer_document = &named->second->document();
            if (std::optional<std::pair<float, float>> const middle = middle_of(*named->second)) {
                x += middle->first;
                y += middle->second;
            }
        }
        pointer_x = x;
        pointer_y = y;
        Hit const hit = held_or(under_pointer());
        // The document it left hears that it is gone.
        if (Realm::Internals* const left = window_of(over_document); left && left != hit.in)
            left->realm.pointer_moved(nullptr, MouseInit {}, false);
        over_document = hit.in->document;
        Realm& at = hit.in->realm;
        at.pointer_moved(hit.element, mouse_init(hit, 0));
        // A drag with the first button held takes the selection along from
        // where the press put the caret.
        if ((buttons & 1) && selecting) {
            if (std::optional<std::pair<dom::Node*, std::uint32_t>> const place = caret_at(hit, selecting_within)) {
                if (std::optional<Realm::SelectionPoints> const now = at.selection())
                    at.set_selection(*now->anchor, now->anchor_offset, *place->first, place->second);
            }
        }
    }

    bool selecting = false; // a press put the caret in text, and its button is still held
    dom::Node const* selecting_within = nullptr; // the editing host that press was in

    void pointer_down(int button)
    {
        Hit const hit = held_or(under_pointer());
        dom::Element* const target = hit.element;
        if (buttons == 0)
            pressed_document = hit.in->document;
        buttons |= button == 0 ? 1 : button == 1 ? 4 : button == 2 ? 2 : 0;
        if (!target)
            return;
        MouseInit const init = mouse_init(hit, button);
        bool const proceed = hit.in->realm.pointer_pressed(*target, init);
        if (!proceed || button != 0 || !target->is_connected())
            return;
        press_default(*target, hit);
    }

    // What a press of the first button does when the page let it through:
    // the focus goes to the nearest focusable element around the target, or
    // to the viewport, and the caret to the text under the pointer.
    void press_default(dom::Element& target, Hit const& hit)
    {
        Realm::Internals& in = realm_of(target).internals();
        dom::Element const* focusable = nullptr;
        for (dom::Node* at = &target; at; at = at->parent()) {
            if (at->is_element() && is_focusable(in, static_cast<dom::Element&>(*at))) {
                focusable = static_cast<dom::Element*>(at);
                break;
            }
        }
        FocusOptions options;
        options.prevent_scroll = true;
        options.focus_visible = false;
        move_focus(in, focusable, options);
        if (!target.is_connected())
            return;
        // Where nothing takes the focus is where Tab goes on from.
        if (!focusable)
            in.focus_start = &target;
        selecting = false;
        Realm& at = realm_of(target);
        // A number field's spin buttons, at its end: the upper half steps
        // up, the lower down.
        if (focusable && focusable->is_html("input") && dom::forms::input_type(*focusable) == "number" && in.hooks.layout_box) {
            if (std::optional<LayoutBox> const box = in.hooks.layout_box(*focusable)) {
                float scroll_y = 0;
                if (in.hooks.scroll_position && in.document)
                    scroll_y = static_cast<float>(in.hooks.scroll_position(*in.document).second);
                if (hit.x >= box->x + box->width - 16 && hit.x <= box->x + box->width) {
                    at.step_number_control(const_cast<dom::Element&>(*focusable), hit.y < box->y - scroll_y + box->height / 2 ? 1 : -1);
                    return;
                }
            }
        }
        // A text control keeps its own selection: the caret where its text
        // was pressed is the window's to place.
        if (focusable && at.text_control(*focusable))
            return;
        // In an editing host the caret keeps to the host's own text, and
        // stands at its start when it has none.
        dom::Element* const editing = at.editing_host(target);
        selecting_within = editing;
        std::optional<std::pair<dom::Node*, std::uint32_t>> place = caret_at(hit, editing);
        if (!place && editing)
            place = std::pair<dom::Node*, std::uint32_t> { editing, 0 };
        if (!place)
            return;
        std::optional<Realm::SelectionPoints> const now = at.selection();
        if (shift && now)
            at.set_selection(*now->anchor, now->anchor_offset, *place->first, place->second);
        else
            at.set_selection(*place->first, place->second, *place->first, place->second);
        selecting = true;
    }

    void pointer_up(int button)
    {
        Hit const hit = held_or(under_pointer());
        buttons &= ~(button == 0 ? 1 : button == 1 ? 4 : button == 2 ? 2 : 0);
        if (button == 0)
            selecting = false;
        hit.in->realm.pointer_released(hit.element, mouse_init(hit, button), true);
    }

    static bool is_root(dom::Node const& node) { return node.parent() && node.parent()->type() == dom::NodeType::Document; }

    // What a wheel or a scrolling key does when the page let it through: the
    // innermost box around the target that a reader can scroll and that has
    // room that way moves, else the page.
    void scroll_from(dom::Node* target, double dx, double dy)
    {
        if (!target)
            return;
        Realm::Internals& in = realm_of(*target).internals();
        if (!in.document)
            return;
        // (What a frame shows is not moved from here, nor the page in its place.)
        if (&target->document() != top().document || (target->is_element() && static_cast<dom::Element&>(*target).is_html("iframe")))
            return;
        for (dom::Node const* at = target; at; at = dom::flat_parent(*at)) {
            if (!at->is_element() || is_root(*at) || !in.hooks.element_scroll || !in.hooks.scroll_element)
                continue;
            auto const& element = static_cast<dom::Element const&>(*at);
            std::optional<ElementScroll> const now = in.hooks.element_scroll(element);
            css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(element) : nullptr;
            if (!now || !now->scrolls || !style)
                continue;
            float const across = style->overflow_x == css::Overflow::Hidden ? 0.0f : static_cast<float>(dx);
            float const down = style->overflow_y == css::Overflow::Hidden ? 0.0f : static_cast<float>(dy);
            float const x = std::clamp(now->x + across, now->least_x, now->range_x);
            float const y = std::clamp(now->y + down, now->least_y, now->range_y);
            if (x != now->x || y != now->y) {
                in.hooks.scroll_element(element, x, y);
                return;
            }
            using Overscroll = css::ScrollStyle::Overscroll;
            css::ScrollStyle const& past = css::scroll_style_of(*style);
            if ((dy != 0 && (past.overscroll_y == Overscroll::Contain || past.overscroll_y == Overscroll::None))
                || (dx != 0 && (past.overscroll_x == Overscroll::Contain || past.overscroll_x == Overscroll::None)))
                return;
        }
        if (in.hooks.scroll_to && in.hooks.scroll_position) {
            std::pair<int, int> const now = in.hooks.scroll_position(*in.document);
            in.hooks.scroll_to(*in.document, now.first + static_cast<int>(std::lround(dx)), now.second + static_cast<int>(std::lround(dy)));
        }
    }

    // The keys that scroll: from the element with the focus, or from where
    // the reader last pressed, which is where the selection is.
    bool scrolling_key(KeyInfo const& info, dom::Element& target)
    {
        Realm& at = realm_of(target);
        Realm::Internals& in = at.internals();
        double const page = static_cast<double>(in.hooks.viewport_height) * 0.875;
        double dx = 0;
        double dy = 0;
        if (info.key == "ArrowDown" || info.key == "ArrowUp")
            dy = info.key == "ArrowDown" ? 40 : -40;
        else if (info.key == "ArrowRight" || info.key == "ArrowLeft")
            dx = info.key == "ArrowRight" ? 40 : -40;
        else if (info.key == "PageDown" || info.key == "PageUp")
            dy = info.key == "PageDown" ? page : -page;
        else
            return false;
        if (ctrl || alt || meta || target.is_html("select") || target.is_html("input"))
            return false;
        dom::Node* from = &target;
        if (target.is_html("body") || is_root(target)) {
            if (std::optional<Realm::SelectionPoints> const now = at.selection(); now && now->focus && now->focus->is_connected())
                from = now->focus;
        }
        scroll_from(from, dx, dy);
        return true;
    }

    void scroll(Sequence const& sequence, Action const& action)
    {
        float const kept_x = pointer_x, kept_y = pointer_y;
        dom::Document const* const kept_document = std::exchange(pointer_document, sequence.document);
        // The wheel turns over a point of its own: the pointer is not moved.
        float x = static_cast<float>(action.x), y = static_cast<float>(action.y);
        if (action.origin == Action::Origin::Element) {
            auto const named = elements.find(sequence.id + ":" + std::to_string(action.element));
            if (named != elements.end() && named->second->is_connected()) {
                pointer_document = &named->second->document();
                if (std::optional<std::pair<float, float>> const middle = middle_of(*named->second)) {
                    x += middle->first;
                    y += middle->second;
                }
            }
        }
        pointer_x = x;
        pointer_y = y;
        Hit const hit = under_pointer();
        if (hit.element && hit.in->realm.wheel(*hit.element, mouse_init(hit, 0), action.delta_x, action.delta_y))
            scroll_from(hit.element, action.delta_x, action.delta_y);
        pointer_document = kept_document;
        pointer_x = kept_x;
        pointer_y = kept_y;
    }

    // --- Sequences ---

    // send_keys' first step (WebDriver §12.5.3 "Element Send Keys"): the
    // element focused unless it has the focus already, its caret then after
    // what it holds.
    void focus_for_keys(Sequence const& sequence)
    {
        auto const named = elements.find(sequence.id + ":0");
        if (named == elements.end() || !named->second->is_element() || !named->second->is_connected())
            return;
        auto& element = static_cast<dom::Element&>(*named->second);
        dom::Element const* const focused = realm.focused_in_tree();
        if (focused == &element)
            return;
        // (Nor does a host lose its selection to have the focus moved out
        // to it from one inside it.)
        if (focused && realm_of(element).editing_host(const_cast<dom::Element&>(*focused)) == &element)
            return;
        Realm::Internals& in = realm_of(element).internals();
        if (!is_focusable(in, element))
            return;
        FocusOptions options;
        options.prevent_scroll = false;
        move_focus(in, &element, options);
        if (realm.focused_in_tree() != &element || !element.is_connected())
            return;
        Realm& at = realm_of(element);
        if (std::optional<Realm::TextControl> const state = at.text_control(element)) {
            dom::forms::TextSelection end;
            end.start = end.end = state->text.size();
            at.select_in_text_control(element, end);
        } else if (at.editing_host(element) == &element) {
            // After its last text, in that text; after its children otherwise.
            dom::Node* last = &element;
            while (!last->is_text() && !last->children().empty() && (last->children().back()->is_text() || !is_atomic_or_break(*last->children().back())))
                last = last->children().back();
            std::uint32_t const length = last->is_text() ? static_cast<std::uint32_t>(js::utf16_from_utf8(static_cast<dom::Text&>(*last).data).size())
                                                         : static_cast<std::uint32_t>(last->children().size());
            at.set_selection(*last, length, *last, length);
        }
    }

    void perform(Sequence const& sequence, Action const& action)
    {
        switch (action.kind) {
        case Action::Kind::Pause: break;
        case Action::Kind::Focus: focus_for_keys(sequence); break;
        case Action::Kind::KeyDown: key_down(action.key); break;
        case Action::Kind::KeyUp: key_up(action.key); break;
        case Action::Kind::PointerMove: pointer_move(sequence, action); break;
        case Action::Kind::PointerDown: pointer_down(action.button); break;
        case Action::Kind::PointerUp: pointer_up(action.button); break;
        case Action::Kind::Scroll: scroll(sequence, action); break;
        }
    }

    void settle(std::string const& id, std::string const& error)
    {
        std::erase_if(elements, [&](auto const& entry) { return entry.first.starts_with(id + ":"); });
        realm.run("window.test_driver_internal && window.test_driver_internal.__sashfold_settle && window.test_driver_internal.__sashfold_settle("
                + id + ", " + json_quoted(error) + ")",
            "<testdriver>");
    }

    // --- The commands ---

    static bool is_id(std::string_view text)
    {
        return !text.empty() && text.size() < 12 && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
    }

    std::string run_command(std::string_view argument)
    {
        std::optional<JsonValue> const asked = JsonValue::parse(argument);
        if (!asked || !asked->is_object())
            return "the actions are not an object";
        JsonValue const* const id = asked->get("id");
        JsonValue const* const sources = asked->get("actions");
        if (!id || !id->is_number() || !sources || !sources->is_array())
            return "the actions have no id or no list";
        Sequence sequence;
        sequence.id = std::to_string(static_cast<long long>(id->as_number()));
        if (JsonValue const* const context = asked->get("context"); context && context->is_number()) {
            auto const named = elements.find(sequence.id + ":" + std::to_string(static_cast<int>(context->as_number())));
            if (named != elements.end())
                sequence.document = &named->second->document();
        }
        for (JsonValue const& source : sources->as_array()) {
            JsonValue const* const type = source.get("type");
            JsonValue const* const list = source.get("actions");
            if (!type || !type->is_string() || !list || !list->is_array())
                return "an input source has no type or no actions";
            std::string const& kind = type->as_string();
            if (kind != "key" && kind != "pointer" && kind != "wheel" && kind != "none")
                return "an input source of an unknown type: " + kind;
            std::size_t tick = 0;
            for (JsonValue const& given : list->as_array()) {
                JsonValue const* const name = given.get("type");
                if (!name || !name->is_string())
                    return "an action has no type";
                std::string const& what = name->as_string();
                Action action;
                action.duration = number_of(given, "duration");
                if (what == "pause") {
                    action.kind = Action::Kind::Pause;
                } else if (kind == "key" && (what == "keyDown" || what == "keyUp")) {
                    JsonValue const* const value = given.get("value");
                    std::u32string const points = value && value->is_string() ? decode_utf8(value->as_string(), true) : std::u32string();
                    if (points.empty())
                        return "a key action has no value";
                    action.kind = what == "keyDown" ? Action::Kind::KeyDown : Action::Kind::KeyUp;
                    action.key = points[0];
                } else if (kind == "pointer" && (what == "pointerDown" || what == "pointerUp")) {
                    action.kind = what == "pointerDown" ? Action::Kind::PointerDown : Action::Kind::PointerUp;
                    action.button = static_cast<int>(number_of(given, "button"));
                } else if ((kind == "pointer" && what == "pointerMove") || (kind == "wheel" && what == "scroll")) {
                    action.kind = what == "scroll" ? Action::Kind::Scroll : Action::Kind::PointerMove;
                    action.x = number_of(given, "x");
                    action.y = number_of(given, "y");
                    action.delta_x = number_of(given, "deltaX");
                    action.delta_y = number_of(given, "deltaY");
                    if (JsonValue const* const origin = given.get("origin")) {
                        if (origin->is_string() && origin->as_string() == "pointer") {
                            action.origin = Action::Origin::Pointer;
                        } else if (origin->is_object()) {
                            action.origin = Action::Origin::Element;
                            action.element = static_cast<int>(number_of(*origin, "element", -1));
                        }
                    }
                } else if (kind == "pointer" && what == "pointerCancel") {
                    action.kind = Action::Kind::Pause;
                } else {
                    return "an action this driver does not know: " + what;
                }
                if (sequence.ticks.size() <= tick)
                    sequence.ticks.resize(tick + 1);
                sequence.ticks[tick++].push_back(action);
            }
        }
        waiting.push_back(std::move(sequence));
        return {};
    }

    // send_keys: "<id>\n<keys>", the element under "<id>:0". The modifiers
    // among the keys are held from where they appear until the NULL key or
    // the end; every other key is pressed and let go.
    std::string keys_command(std::string_view argument)
    {
        std::size_t const line = argument.find('\n');
        if (line == std::string_view::npos || !is_id(argument.substr(0, line)))
            return "send_keys without an id";
        Sequence sequence;
        sequence.id = std::string(argument.substr(0, line));
        auto const tick = [&](Action::Kind kind, char32_t key) {
            Action action;
            action.kind = kind;
            action.key = key;
            sequence.ticks.push_back({ action });
        };
        tick(Action::Kind::Focus, 0);
        std::vector<char32_t> modifiers;
        auto const release = [&] {
            for (auto at = modifiers.rbegin(); at != modifiers.rend(); ++at)
                tick(Action::Kind::KeyUp, *at);
            modifiers.clear();
        };
        for (char32_t const c : decode_utf8(argument.substr(line + 1), true)) {
            if (c == 0xE000) {
                release();
            } else if (key_info(c).modifier != 0) {
                if (std::find(modifiers.begin(), modifiers.end(), c) == modifiers.end()) {
                    modifiers.push_back(c);
                    tick(Action::Kind::KeyDown, c);
                }
            } else {
                tick(Action::Kind::KeyDown, c);
                tick(Action::Kind::KeyUp, c);
            }
        }
        release();
        waiting.push_back(std::move(sequence));
        return {};
    }
};

InputDriver::InputDriver(Realm& realm, Host host)
    : m_impl(new Impl(realm, std::move(host)))
{
}

InputDriver::~InputDriver()
{
    delete m_impl;
}

std::optional<std::string> InputDriver::command(std::string_view command, dom::Node* node, std::string_view argument)
{
    if (!command.starts_with("actions."))
        return std::nullopt;
    if (command == "actions.element") {
        std::size_t const colon = argument.find(':');
        if (!node || colon == std::string_view::npos || !Impl::is_id(argument.substr(0, colon)) || !Impl::is_id(argument.substr(colon + 1)))
            return std::string("an element without its place in a sequence");
        m_impl->elements[std::string(argument)] = node;
        return std::string();
    }
    if (command == "actions.run")
        return m_impl->run_command(argument);
    if (command == "actions.keys") {
        std::string error = m_impl->keys_command(argument);
        return error;
    }
    return std::string("a command this driver does not know");
}

bool InputDriver::busy() const
{
    return !m_impl->waiting.empty();
}

bool InputDriver::step()
{
    if (m_impl->waiting.empty())
        return false;
    // One entry for the whole tick: a frame a listener takes away, and the
    // elements in it, last until the tick is done.
    Realm::Internals::HostEntry const entry(m_impl->top().agent);
    // Input comes after a frame has shown the page, which has settled what
    // has the focus at first.
    (void)flush_autofocus_candidates(m_impl->top());
    Sequence& sequence = m_impl->waiting.front();
    if (sequence.next < sequence.ticks.size()) {
        // The tick is copied: what it runs may ask for another sequence.
        std::vector<Action> const tick = sequence.ticks[sequence.next++];
        double wait = 0;
        for (Action const& action : tick) {
            m_impl->perform(m_impl->waiting.front(), action);
            wait = std::max(wait, action.duration);
        }
        if (wait > 0 && m_impl->host.wait)
            m_impl->host.wait(wait);
        return true;
    }
    std::string const id = sequence.id;
    m_impl->waiting.pop_front();
    m_impl->settle(id, {});
    return true;
}

std::string_view InputDriver::vendor_script()
{
    return R"JS((function () {
    var automation = window.__sashfold_automation;
    if (typeof automation !== "function")
        return;
    var internal = window.test_driver_internal;
    var waiting = {};
    var last = 0;
    // The runner's word that a sequence is done (or could not be carried out).
    internal.__sashfold_settle = function (id, error) {
        var entry = waiting[id];
        delete waiting[id];
        if (!entry)
            return;
        if (error)
            entry.reject(new Error(error));
        else
            entry.resolve();
    };
    // The promise of a sequence the runner took; `held` keeps the elements
    // it names alive until then.
    function asked(id, held, error) {
        return new Promise(function (resolve, reject) {
            if (error)
                reject(new Error(error));
            else
                waiting[id] = { resolve: resolve, reject: reject, held: held };
        });
    }
    // `context`: a node of the document whose viewport the actions are in.
    function run(actions, context) {
        var id = ++last;
        var elements = [];
        var plain = actions.map(function (source) {
            var copy = {};
            for (var name in source)
                copy[name] = source[name];
            copy.actions = source.actions.map(function (action) {
                var one = {};
                for (var name in action)
                    one[name] = action[name];
                if (one.origin && typeof one.origin === "object") {
                    elements.push(one.origin);
                    one.origin = { element: elements.length - 1 };
                }
                return one;
            });
            return copy;
        });
        var asks = { id: id, actions: plain };
        if (context) {
            elements.push(context);
            asks.context = elements.length - 1;
        }
        for (var i = 0; i < elements.length; ++i)
            automation("actions.element", elements[i], id + ":" + i);
        return asked(id, elements, automation("actions.run", null, JSON.stringify(asks)));
    }
    internal.action_sequence = function (actions, context) {
        var node = null;
        try {
            node = context && context !== window ? context.document.documentElement : null;
        } catch (crossOrigin) {
        }
        return run(actions, node);
    };
    internal.click = function (element, coords) {
        return run([{ type: "pointer", id: "click", parameters: { pointerType: "mouse" }, actions: [
            { type: "pointerMove", x: coords.x, y: coords.y, origin: "viewport" },
            { type: "pointerDown", button: 0 },
            { type: "pointerUp", button: 0 }] }], element.ownerDocument !== document ? element : null);
    };
    internal.send_keys = function (element, keys) {
        var id = ++last;
        automation("actions.element", element, id + ":0");
        return asked(id, [element], automation("actions.keys", null, id + "\n" + keys));
    };
})();
)JS";
}

}
