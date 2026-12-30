// What is shown over the page (HTML §4.11.4, §4.11.5, §6.12): popovers and
// dialogs. How each opens and closes and which others close with it, where
// the focus goes and where it comes back to, what Escape and a press outside
// close, and the buttons whose commands do any of it.
//
// Everything open is kept in the document's own list, in the order it was
// opened (dom::Document::showing), which the layout stacks by. Not here:
// CloseWatcher objects.

#include "bindings/Internal.h"
#include "bindings/NodeSupport.h"

#include "dom/Focus.h"
#include "dom/Forms.h"

#include <algorithm>
#include <utility>

namespace sashfold::bindings {

namespace {

enum class PopoverKind : std::uint8_t { None, Auto, Manual, Hint };

// The popover attribute's state: auto when empty or "auto", manual and hint
// by name, manual for any other value; none without the attribute.
PopoverKind popover_kind_said(std::string_view attribute)
{
    std::string const value = ascii_lower(attribute);
    if (value.empty() || value == "auto")
        return PopoverKind::Auto;
    if (value == "hint")
        return PopoverKind::Hint;
    return PopoverKind::Manual;
}

PopoverKind popover_kind(dom::Element const& element)
{
    dom::Attr const* const attribute = element.find_attribute("popover");
    return attribute != nullptr ? popover_kind_said(attribute->value) : PopoverKind::None;
}

// The kind an open popover is open as: an auto one opened inside a hint is one.
PopoverKind shown_as(dom::Element const& element)
{
    PopoverKind const kind = popover_kind(element);
    return kind == PopoverKind::Auto && element.document().open_as_hint.contains(&element) ? PopoverKind::Hint : kind;
}

// "Check popover validity": an error answers the script; nullopt with
// `valid` false is a popover already in the state asked for, which is no
// error and does nothing.
struct PopoverCheck {
    bool valid = false;
    std::optional<std::pair<std::string_view, std::string_view>> error;
};

PopoverCheck check_popover_validity(dom::Element const& element, bool expected_open)
{
    if (popover_kind(element) == PopoverKind::None)
        return { false, std::pair<std::string_view, std::string_view> { "NotSupportedError", "The element is not a popover." } };
    if (element.popover_open() != expected_open)
        return { false, std::nullopt };
    if (!element.is_connected())
        return { false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "The popover is not in a document." } };
    if (element.document().fullscreen() == &element)
        return { false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "The popover is the fullscreen element." } };
    if (element.modal())
        return { false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "The popover is open as a modal dialog." } };
    return { true, std::nullopt };
}

// beforetoggle at what opens or closes (a ToggleEvent, cancelable on the way
// open); true unless a listener canceled the opening.
bool fire_beforetoggle(Realm::Internals& in, dom::Element& element, bool opening, dom::Element const* source = nullptr)
{
    Realm::Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* event = in.new_event("ToggleEvent", "beforetoggle", false, opening);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->old_state = opening ? "closed" : "open";
    event->new_state = opening ? "open" : "closed";
    event->source_value = source ? js::Value::object(in.wrap(const_cast<dom::Element&>(*source))) : js::Value::null();
    in.dispatch(*event, in.wrap(element));
    return !opening || !event->default_prevented;
}

bool shadow_including_inclusive_ancestor(dom::Node const& ancestor, dom::Node const* node)
{
    for (; node != nullptr; node = node->parent_or_host()) {
        if (node == &ancestor)
            return true;
    }
    return false;
}

// The document's open popovers of a kind, the first opened first (the auto
// popover list and the hint popover list).
std::vector<dom::Element*> open_popovers(dom::Document const& document, PopoverKind kind)
{
    std::vector<dom::Element*> found;
    for (dom::Element* const element : document.showing()) {
        if (element->popover_open() && shown_as(*element) == kind)
            found.push_back(element);
    }
    return found;
}

// The open auto or hint popover a node is in, itself first.
dom::Element* popover_around(dom::Node const* node)
{
    for (dom::Node const* at = node; at != nullptr; at = dom::flat_parent(*at)) {
        if (!at->is_element())
            continue;
        auto& element = const_cast<dom::Element&>(static_cast<dom::Element const&>(*at));
        PopoverKind const kind = popover_kind(element);
        if (element.popover_open() && (kind == PopoverKind::Auto || kind == PopoverKind::Hint))
            return &element;
    }
    return nullptr;
}

// The popover a button opens or closes: its command's, when that is one of a
// popover's, else its popover target (§6.12.3). Null for a disabled one.
dom::Element* popover_named(dom::Element& button)
{
    bool const is_button = button.is_html("button");
    if ((!is_button && !button.is_html("input")) || dom::forms::actually_disabled(button))
        return nullptr;
    // One that submits or resets a form does that and nothing else.
    std::string const type = is_button ? dom::forms::attribute_lower(button, "type") : dom::forms::input_type(button);
    if (type != "button" && dom::forms::form_owner(button) != nullptr)
        return nullptr;
    if (!is_button) {
        if (type != "button" && type != "submit" && type != "image" && type != "reset")
            return nullptr;
    }
    if (is_button && button.has_attribute("commandfor")) {
        std::string const command = ascii_lower(attribute_or_empty(button, "command"));
        dom::Element* const target = referenced_element(button, "commandfor");
        if (command == "toggle-popover" || command == "show-popover" || command == "hide-popover")
            return target != nullptr && popover_kind(*target) != PopoverKind::None ? target : nullptr;
        return nullptr;
    }
    dom::Element* const target = referenced_element(button, "popovertarget");
    return target != nullptr && popover_kind(*target) != PopoverKind::None ? target : nullptr;
}

// The open popover a button around a node opens (its nearest target popover).
dom::Element* popover_invoked_around(dom::Node const* node)
{
    for (dom::Node const* at = node; at != nullptr; at = dom::flat_parent(*at)) {
        if (!at->is_element())
            continue;
        auto& element = const_cast<dom::Element&>(static_cast<dom::Element const&>(*at));
        dom::Element* const target = popover_named(element);
        if (target != nullptr && target->popover_open() && popover_kind(*target) != PopoverKind::Manual)
            return target;
    }
    return nullptr;
}

// The open popover something opens from inside of ("topmost popover
// ancestor"): around it in the page, or around the button that opened it.
dom::Element* popover_ancestor(dom::Element const& element, dom::Element const* source)
{
    dom::Element* const around = popover_around(dom::flat_parent(element));
    dom::Element* const from = source != nullptr ? popover_around(source) : nullptr;
    if (around == nullptr || from == nullptr)
        return around != nullptr ? around : from;
    // The later opened of the two is the nearer.
    std::vector<dom::Element*> const& showing = element.document().showing();
    return std::find(showing.begin(), showing.end(), around) > std::find(showing.begin(), showing.end(), from) ? around : from;
}

// Whether a popover was opened from inside another, however far in.
bool opened_inside(dom::Element const& popover, dom::Element const& outer)
{
    dom::Element const* at = &popover;
    for (std::size_t steps = 0; at != nullptr && steps < 1000; ++steps) {
        auto const from = at->document().opened_from.find(at);
        at = popover_ancestor(*at, from == at->document().opened_from.end() ? nullptr : from->second);
        if (at == &outer)
            return true;
    }
    return false;
}

// Focus comes back to what had it before a popover or dialog took it.
void give_focus_back(Realm::Internals& in, dom::Element& element, bool wanted)
{
    auto& kept = element.document().focus_before;
    auto const before = kept.find(&element);
    if (before == kept.end())
        return;
    dom::Element const* const to = before->second;
    kept.erase(before);
    if (!wanted || !to->is_connected())
        return;
    if (dom::focus::is_focusable_area(*to, focus_environment(in)))
        move_focus(in, to, FocusOptions { true, std::nullopt });
}

// "Hide popover": beforetoggle (unless told not to fire events), closed, the
// toggle event queued, and the focus given back when it was inside.
void hide_popover(Realm::Internals& in, dom::Element& element, bool focus_previous, bool fire_events, dom::Element const* source = nullptr)
{
    if (!element.popover_open())
        return;
    if (fire_events) {
        ++in.popovers_hiding;
        fire_beforetoggle(in, element, false, source);
        --in.popovers_hiding;
        // A listener may have closed it, or taken it away, meanwhile.
        if (!element.popover_open())
            return;
    }
    element.set_popover_open(false);
    in.realm.note_mutation();
    if (fire_events)
        queue_toggle_event(in, element, true, false, source);
    dom::Element const* const focused = focused_element(in);
    give_focus_back(in, element, focus_previous && focused != nullptr && shadow_including_inclusive_ancestor(element, focused));
}

// "Hide all popovers until" a popover, or every one for null: those opened
// after it, the last opened first; the hints with any auto popover.
void hide_popovers_until(Realm::Internals& in, dom::Document& document, dom::Element const* endpoint, bool focus_previous, bool fire_events)
{
    js::Interpreter::Roots const roots(in.interpreter);
    auto const unwind = [&](PopoverKind kind, dom::Element const* until) {
        std::vector<dom::Element*> const open = open_popovers(document, kind);
        for (dom::Element* const each : open)
            in.interpreter.root(js::Value::object(in.wrap(*each)));
        for (auto it = open.rbegin(); it != open.rend() && *it != until; ++it)
            hide_popover(in, **it, focus_previous, fire_events);
    };
    if (endpoint != nullptr && shown_as(*endpoint) == PopoverKind::Hint) {
        unwind(PopoverKind::Hint, endpoint);
        // The auto popover the hints were opened inside of stays.
        dom::Element const* around = endpoint;
        for (std::size_t steps = 0; around != nullptr && shown_as(*around) == PopoverKind::Hint && steps < 1000; ++steps) {
            auto const from = document.opened_from.find(around);
            around = popover_ancestor(*around, from == document.opened_from.end() ? nullptr : from->second);
        }
        unwind(PopoverKind::Auto, around);
        return;
    }
    unwind(PopoverKind::Hint, nullptr);
    unwind(PopoverKind::Auto, endpoint);
}

// The dialog focusing steps (§4.11.4) and the popover ones (§6.12): the
// element itself or the first inside that asks for the focus; else, for a
// dialog, the first that Tab reaches, or the dialog itself.
void focus_inside(Realm::Internals& in, dom::Element& subject)
{
    dom::focus::Environment const env = focus_environment(in);
    bool const dialog = subject.is_html("dialog");
    dom::Element const* control = subject.has_attribute("autofocus") ? &subject : nullptr;
    if (control == nullptr)
        control = dom::focus::first_inside(subject, env, true);
    if (control == nullptr && dialog)
        control = dom::focus::first_inside(subject, env, false);
    if (control == nullptr && !dialog)
        return;
    if (control == nullptr)
        control = &subject;
    if (control == &subject) {
        if (dom::Element const* const delegate = dom::focus::focus_delegate(subject, env))
            control = delegate;
    }
    if (dom::focus::is_focusable_area(*control, env))
        move_focus(in, control, FocusOptions {});
    else if (subject.modal() && focused_element(in) != nullptr && !dom::focus::is_focusable_area(*focused_element(in), env))
        move_focus(in, nullptr);
    // The page's own autofocus has had its turn.
    if (control != &subject || subject.has_attribute("autofocus") || dialog)
        in.autofocus_processed = true;
}

// "Show popover". Opening an auto popover (or a hint) closes the others of
// its kind but for the ones it opens from inside of.
Native show_popover(Realm::Internals& in, dom::Element& element, dom::Element const* source, bool throw_exceptions)
{
    auto const refused = [&](PopoverCheck const& check) -> Native {
        if (check.error && throw_exceptions)
            return in.throw_dom_exception(check.error->first, check.error->second);
        return js::Value::undefined();
    };
    // A document that is shown nowhere shows no popover, and none opens from
    // the events of one that closes.
    auto const elsewhere = [&]() -> PopoverCheck {
        if (realm_of_document(in, element.document()) == nullptr)
            return { false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "The popover's document is not active." } };
        return { true, std::nullopt };
    };
    if (popover_kind(element) != PopoverKind::None && !element.popover_open()) {
        if (PopoverCheck const check = elsewhere(); !check.valid)
            return refused(check);
        if (in.popovers_hiding > 0 && popover_kind(element) != PopoverKind::Manual)
            return refused({ false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "Another popover is being hidden." } });
    }
    dom::Document* const document = &element.document();
    if (PopoverCheck const check = check_popover_validity(element, false); !check.valid)
        return refused(check);
    if (!fire_beforetoggle(in, element, true, source))
        return js::Value::undefined();
    // The listeners may have changed everything.
    if (PopoverCheck const again = check_popover_validity(element, false); !again.valid)
        return refused(again);
    if (&element.document() != document)
        return refused({ false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "The popover moved to another document." } });
    PopoverKind const kind = popover_kind(element);
    dom::Element const* before = nullptr;
    bool as_hint = kind == PopoverKind::Hint;
    if (kind == PopoverKind::Auto || kind == PopoverKind::Hint) {
        dom::Element* const ancestor = popover_ancestor(element, source);
        // An auto popover opened from inside a hint is a hint while it is open.
        as_hint = as_hint || (ancestor != nullptr && shown_as(*ancestor) == PopoverKind::Hint);
        if (!as_hint) {
            hide_popovers_until(in, element.document(), ancestor, false, true);
        } else {
            // A hint leaves the auto popovers as they are.
            js::Interpreter::Roots const roots(in.interpreter);
            std::vector<dom::Element*> const hints = open_popovers(element.document(), PopoverKind::Hint);
            for (dom::Element* const each : hints)
                in.interpreter.root(js::Value::object(in.wrap(*each)));
            for (auto it = hints.rbegin(); it != hints.rend() && *it != ancestor; ++it)
                hide_popover(in, **it, false, true);
        }
        if (popover_kind(element) != kind) {
            if (throw_exceptions)
                return in.throw_dom_exception("InvalidStateError", "The popover changed while it was being shown.");
            return js::Value::undefined();
        }
        if (PopoverCheck const last = check_popover_validity(element, false); !last.valid)
            return refused(last);
        // Only the first of a stack gives the focus back.
        if (open_popovers(element.document(), PopoverKind::Auto).empty())
            before = focused_element(in);
    }
    element.set_popover_open(true);
    in.realm.note_mutation();
    if (as_hint && kind == PopoverKind::Auto)
        document->open_as_hint.insert(&element);
    if (source != nullptr)
        document->opened_from[&element] = source;
    if (kind != PopoverKind::Manual)
        document->watch_close(element);
    focus_inside(in, element);
    if (before != nullptr && element.popover_open() && popover_kind(element) != PopoverKind::None)
        element.document().focus_before[&element] = before;
    queue_toggle_event(in, element, false, true, source);
    return js::Value::undefined();
}

Native hide_popover_checked(Realm::Internals& in, dom::Element& element, bool throw_exceptions, dom::Element const* source = nullptr)
{
    PopoverCheck const check = check_popover_validity(element, true);
    if (!check.valid) {
        if (check.error && throw_exceptions)
            return in.throw_dom_exception(check.error->first, check.error->second);
        return js::Value::undefined();
    }
    // What was opened after it in its own list goes with it, and the hints
    // opened from inside it.
    PopoverKind const kind = shown_as(element);
    if (kind == PopoverKind::Auto || kind == PopoverKind::Hint) {
        js::Interpreter::Roots const roots(in.interpreter);
        std::vector<dom::Element*> after;
        for (PopoverKind const each : { PopoverKind::Hint, PopoverKind::Auto }) {
            if (each == PopoverKind::Auto && kind == PopoverKind::Hint)
                continue;
            std::vector<dom::Element*> const open = open_popovers(element.document(), each);
            for (auto it = open.rbegin(); it != open.rend() && *it != &element; ++it) {
                if (each == kind || opened_inside(**it, element))
                    after.push_back(*it);
            }
        }
        for (dom::Element* const each : after)
            in.interpreter.root(js::Value::object(in.wrap(*each)));
        for (dom::Element* const each : after)
            hide_popover(in, *each, true, true);
    }
    hide_popover(in, element, true, true, source);
    return js::Value::undefined();
}

// --- Dialogs --------------------------------------------------------------------------

enum class ClosedBy : std::uint8_t { None, CloseRequest, Any };

// What closes a dialog besides the page: nothing, Escape, or a press outside
// it too. A modal one that does not say is closed by Escape.
ClosedBy closed_by(dom::Element const& dialog)
{
    std::string const said = dom::forms::attribute_lower(dialog, "closedby");
    if (said == "any")
        return ClosedBy::Any;
    if (said == "closerequest")
        return ClosedBy::CloseRequest;
    if (said == "none")
        return ClosedBy::None;
    return dialog.modal() ? ClosedBy::CloseRequest : ClosedBy::None;
}

bool dialog_open(dom::Element const& element)
{
    return element.is_html("dialog") && element.has_attribute("open");
}

// The open dialogs, the last opened last; ones the markup opened come before
// any the page did.
std::vector<dom::Element*> open_dialogs(dom::Document& document)
{
    std::vector<dom::Element*> found;
    std::vector<dom::Node*> pending { &document };
    std::vector<dom::Element*> const& showing = document.showing();
    while (!pending.empty()) {
        dom::Node* const current = pending.back();
        pending.pop_back();
        if (current->is_element()) {
            auto& element = static_cast<dom::Element&>(*current);
            if (dialog_open(element) && std::find(showing.begin(), showing.end(), &element) == showing.end())
                found.push_back(&element);
            if (dom::ShadowRoot* const shadow = element.shadow_root())
                pending.push_back(shadow);
        }
        auto const& children = current->children();
        for (auto it = children.rbegin(); it != children.rend(); ++it)
            pending.push_back(*it);
    }
    for (dom::Element* const element : showing) {
        if (dialog_open(*element))
            found.push_back(element);
    }
    return found;
}

Native show_dialog(Realm::Internals& in, dom::Element& dialog, bool modal, dom::Element const* source = nullptr)
{
    if (dialog.has_attribute("open")) {
        if (dialog.modal() == modal)
            return js::Value::undefined();
        return in.throw_dom_exception("InvalidStateError", modal ? "The dialog is already open, and not as a modal one." : "The dialog is already open as a modal one.");
    }
    if (modal && realm_of_document(in, dialog.document()) == nullptr)
        return in.throw_dom_exception("InvalidStateError", "The dialog's document is not active.");
    if (modal && !dialog.is_connected())
        return in.throw_dom_exception("InvalidStateError", "The dialog is not in a document.");
    if (modal && dialog.popover_open())
        return in.throw_dom_exception("InvalidStateError", "The dialog is already open as a popover.");
    if (!fire_beforetoggle(in, dialog, true, source))
        return js::Value::undefined();
    if (dialog.has_attribute("open") || (modal && (!dialog.is_connected() || dialog.popover_open())))
        return js::Value::undefined();
    queue_toggle_event(in, dialog, false, true, source, true);
    set_attribute(in, dialog, "open", "");
    if (modal)
        dialog.set_modal(true);
    dom::Element const* const had = focused_element(in);
    dom::Document& document = dialog.document();
    if (had != nullptr)
        document.focus_before[&dialog] = had;
    else
        document.focus_before.erase(&dialog);
    hide_popovers_until(in, document, popover_ancestor(dialog, nullptr), false, true);
    if (dialog.is_connected() && dialog.has_attribute("open"))
        focus_inside(in, dialog);
    return js::Value::undefined();
}

// "Request to close the dialog": cancel first, which a listener may stop.
void request_close(Realm::Internals& in, dom::Element& dialog, std::optional<std::string> const& result, bool may_cancel, dom::Element const* source = nullptr)
{
    if (!dialog_open(dialog) || !dialog.is_connected() || in.asking_dialog == &dialog || realm_of_document(in, dialog.document()) == nullptr)
        return;
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(dialog)));
    dom::Element* const asked = std::exchange(in.asking_dialog, &dialog);
    bool const proceed = in.realm.dispatch_event(&dialog, "cancel", Realm::EventInit { false, may_cancel, false });
    in.asking_dialog = asked;
    if (!proceed && may_cancel) {
        in.close_refused = true;
        return;
    }
    close_dialog(in, dialog, result, source);
}

// The open dialog a press landed in; null for one on a modal dialog's
// backdrop, which is outside it.
dom::Element* dialog_pressed(Realm::Internals& in, dom::Element& target, float x, float y)
{
    if (target.is_html("dialog") && target.modal() && in.hooks.layout_box) {
        std::optional<LayoutBox> const box = in.hooks.layout_box(target);
        std::pair<int, int> const scrolled = in.hooks.scroll_position ? in.hooks.scroll_position(*in.document) : std::pair<int, int> { 0, 0 };
        float const at_x = x + static_cast<float>(scrolled.first);
        float const at_y = y + static_cast<float>(scrolled.second);
        if (box && (at_x < box->x || at_y < box->y || at_x >= box->x + box->width || at_y >= box->y + box->height))
            return nullptr;
    }
    for (dom::Node* at = &target; at != nullptr; at = dom::flat_parent(*at)) {
        if (at->is_element() && dialog_open(static_cast<dom::Element&>(*at)))
            return static_cast<dom::Element*>(at);
    }
    return nullptr;
}

dom::Element* popover_pressed(dom::Element& target)
{
    dom::Element* const inside = popover_around(&target);
    dom::Element* const invoked = popover_invoked_around(&target);
    if (inside == nullptr || invoked == nullptr)
        return inside != nullptr ? inside : invoked;
    std::vector<dom::Element*> const& showing = target.document().showing();
    return std::find(showing.begin(), showing.end(), inside) > std::find(showing.begin(), showing.end(), invoked) ? inside : invoked;
}

}

namespace {

// Whether an element is shown inside a dialog: in its own tree, in a shadow
// tree in it, or slotted into it.
bool shown_inside(dom::Element const& dialog, dom::Node const* at)
{
    while (at != nullptr && at != &dialog)
        at = dom::flat_parent(*at);
    return at != nullptr;
}

}

void close_dialog(Realm::Internals& in, dom::Element& dialog, std::optional<std::string> const& result, dom::Element const* source)
{
    // HTML §4.11.4 "close the dialog": its close event comes in a task.
    if (!dialog.has_attribute("open"))
        return;
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(dialog)));
    fire_beforetoggle(in, dialog, false, source);
    if (!dialog.has_attribute("open"))
        return;
    queue_toggle_event(in, dialog, true, false, source, true);
    bool const modal = dialog.modal();
    dom::Element* const closing = std::exchange(in.closing_dialog, &dialog);
    remove_attribute(in, dialog, "open");
    in.closing_dialog = closing;
    dialog.set_modal(false);
    if (result)
        in.dialog_results[&dialog] = *result;
    dom::Element const* const focused = focused_element(in);
    give_focus_back(in, dialog, modal || shown_inside(dialog, focused));
    in.post_task([&in, &dialog] { in.realm.dispatch_event(&dialog, "close", Realm::EventInit { false, false, false }); });
}

void dialog_open_written(Realm::Internals& in, dom::Element& dialog, bool was_open)
{
    bool const open = dialog.has_attribute("open");
    if (open && !was_open) {
        dialog.document().note_showing(dialog, true);
        dialog.document().watch_close(dialog);
    } else if (!open) {
        // One that lost its attribute blocks the page no longer.
        dialog.set_modal(false);
        if (!dialog.popover_open())
            dialog.document().note_showing(dialog, false);
        if (was_open && in.closing_dialog != &dialog)
            dialog.document().focus_before.erase(&dialog);
    }
}

void popover_attribute_written(Realm::Internals& in, dom::Element& element, std::optional<std::string> const& old_value)
{
    if (!element.popover_open())
        return;
    // The kind it was shown as is the one it stays: a change hides it.
    if (old_value && popover_kind_said(*old_value) == popover_kind(element))
        return;
    hide_popover(in, element, true, true);
}

void top_layer_removed(dom::Node& subtree)
{
    if (subtree.document().showing().empty())
        return;
    std::vector<dom::Element*> const showing = subtree.document().showing();
    for (dom::Element* const element : showing) {
        if (!shadow_including_inclusive_ancestor(subtree, element))
            continue;
        element->set_popover_open(false);
        element->set_modal(false);
        element->document().note_showing(*element, false);
        element->document().focus_before.erase(element);
    }
}

bool close_requested(Realm::Internals& in)
{
    // "Process close watchers": the last group's, the last opened first, but
    // for the dialogs that do not let Escape close them.
    dom::Document& document = *in.document;
    js::Interpreter::Roots const roots(in.interpreter);
    bool processed = false;
    // A page may refuse once for each time the reader acts on it.
    auto const ask = [&](dom::Element& element) {
        processed = true;
        if (element.popover_open()) {
            (void)hide_popover_checked(in, element, false);
            if (in.interpreter.has_exception())
                in.interpreter.clear_exception();
            return true;
        }
        request_close(in, element, std::nullopt,
            in.has_been_active && !in.close_refused && document.close_groups.size() < document.close_groups_allowed);
        return !dialog_open(element);
    };
    auto const closes = [](dom::Element const& element) { return element.popover_open() || (dialog_open(element) && closed_by(element) != ClosedBy::None); };
    if (!document.close_groups.empty()) {
        std::vector<dom::Element*> const group = document.close_groups.back();
        for (dom::Element* const element : group)
            in.interpreter.root(js::Value::object(in.wrap(*element)));
        for (auto it = group.rbegin(); it != group.rend(); ++it) {
            if (closes(**it) && !ask(**it))
                return true;
        }
    } else {
        // Nothing the page opened: the last dialog its markup has open.
        std::vector<dom::Element*> const dialogs = open_dialogs(document);
        if (!dialogs.empty() && closes(*dialogs.back()))
            ask(*dialogs.back());
    }
    if (document.close_groups_allowed > 1)
        --document.close_groups_allowed;
    return processed;
}

void light_dismiss_pressed(Realm::Internals& in, dom::Element& target, float x, float y)
{
    in.close_refused = false;
    in.pressed_popover = popover_pressed(target);
    in.pressed_dialog = dialog_pressed(in, target, x, y);
}

void light_dismiss_released(Realm::Internals& in, dom::Element& target, float x, float y)
{
    dom::Element* const popover = popover_pressed(target);
    dom::Element* const dialog = dialog_pressed(in, target, x, y);
    bool const same_popover = popover == in.pressed_popover;
    bool const same_dialog = dialog == in.pressed_dialog;
    in.pressed_popover = nullptr;
    in.pressed_dialog = nullptr;
    // What was pressed took itself away: the press was on something the page
    // did, not beside what is open.
    if (in.pressed_target != nullptr && !in.pressed_target->is_connected())
        return;
    // A press and its release outside: the popovers it was outside of go,
    // and then the last dialog, when it lets a press close it.
    dom::Document& document = target.document();
    if (same_popover)
        hide_popovers_until(in, document, popover, false, true);
    if (!same_dialog)
        return;
    std::vector<dom::Element*> const dialogs = open_dialogs(document);
    if (dialogs.empty() || dialogs.back() == dialog || closed_by(*dialogs.back()) != ClosedBy::Any)
        return;
    request_close(in, *dialogs.back(), std::nullopt, in.has_been_active && !in.close_refused);
}

void run_invoker(Realm::Internals& in, dom::Element& button, dom::Node const& event_target)
{
    if (dom::forms::actually_disabled(button))
        return;
    // A command first (§4.10.6, "the button's command"): the event at its
    // element, which may stop it, then what the command does.
    if (dom::Element* const target = button.is_html("button") ? referenced_element(button, "commandfor") : nullptr) {
        std::string const written = attribute_or_empty(button, "command");
        std::string const command = ascii_lower(written);
        bool const custom = written.starts_with("--");
        bool const for_popover = command == "toggle-popover" || command == "show-popover" || command == "hide-popover";
        bool const for_dialog = command == "show-modal" || command == "close" || command == "request-close";
        if (!custom && !(for_popover && popover_kind(*target) != PopoverKind::None) && !(for_dialog && target->is_html("dialog")))
            return;
        js::Interpreter::Roots const roots(in.interpreter);
        in.interpreter.root(js::Value::object(in.wrap(*target)));
        EventObject* const event = in.new_event("CommandEvent", "command", false, true);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        event->composed = true;
        event->members.push_back(in.string(custom ? written : command));
        event->members.push_back(js::Value::object(in.wrap(button)));
        if (!in.dispatch(*event, in.wrap(*target)) || !target->is_connected() || custom)
            return;
        std::optional<std::string> const value = button.has_attribute("value") ? std::optional(attribute_or_empty(button, "value")) : std::nullopt;
        if (for_popover) {
            if (target->popover_open() && command != "show-popover")
                (void)hide_popover_checked(in, *target, false, &button);
            else if (!target->popover_open() && command != "hide-popover")
                (void)show_popover(in, *target, &button, false);
        } else if (command == "show-modal") {
            if (!target->has_attribute("open"))
                (void)show_dialog(in, *target, true, &button);
        } else if (command == "close") {
            close_dialog(in, *target, value, &button);
        } else {
            request_close(in, *target, value, true, &button);
        }
        if (in.interpreter.has_exception())
            in.interpreter.clear_exception();
        return;
    }
    // A popover target button's activation (§6.12.3): nothing for a click
    // from inside that popover.
    dom::Element* const popover = popover_named(button);
    if (popover == nullptr)
        return;
    if (popover != &button && shadow_including_inclusive_ancestor(*popover, &event_target) && shadow_including_inclusive_ancestor(button, popover))
        return;
    std::string const action = dom::forms::attribute_lower(button, "popovertargetaction");
    if (popover->popover_open() && action != "show")
        (void)hide_popover_checked(in, *popover, false, &button);
    else if (!popover->popover_open() && action != "hide")
        (void)show_popover(in, *popover, &button, false);
    if (in.interpreter.has_exception())
        in.interpreter.clear_exception();
}

void install_top_layer(Realm::Internals& in, js::Object& html_element)
{
    // HTML §6.12.1: showPopover(options), hidePopover(), togglePopover(force
    // or options); the options' source is the element it opens from.
    auto const source_in = [](Realm::Internals& internals, js::Value const& options) -> std::optional<dom::Element const*> {
        if (!options.is_object())
            return nullptr;
        std::optional<js::Value> const given = internals.interpreter.get(options, "source");
        if (!given)
            return std::nullopt;
        dom::Node const* const node = internals.realm.node_of(*given);
        if (!given->is_undefined() && !(node != nullptr && node->is_element() && static_cast<dom::Element const*>(node)->is_html())) {
            (void)internals.interpreter.throw_type_error("The source of a popover is not of type 'HTMLElement'.");
            return std::nullopt;
        }
        return static_cast<dom::Element const*>(node);
    };
    element_method(in, html_element, "showPopover", 0, [source_in](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<dom::Element const*> const source = source_in(internals, js::argument(args, 0));
        return source ? show_popover(internals, e, *source, true) : Native(std::nullopt);
    });
    element_method(in, html_element, "hidePopover", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return hide_popover_checked(internals, e, true);
    });
    element_method(in, html_element, "togglePopover", 0, [source_in](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        js::Value const given = js::argument(args, 0);
        std::optional<bool> force;
        if (given.is_object()) {
            std::optional<js::Value> const value = internals.interpreter.get(given, "force");
            if (!value)
                return std::nullopt;
            if (!value->is_undefined())
                force = js::Interpreter::to_boolean(*value);
        } else if (!given.is_undefined()) {
            force = js::Interpreter::to_boolean(given);
        }
        std::optional<dom::Element const*> const source = source_in(internals, given);
        if (!source)
            return std::nullopt;
        if (e.popover_open() && force != true) {
            if (!hide_popover_checked(internals, e, true))
                return std::nullopt;
        } else if (!e.popover_open() && force != false) {
            if (!show_popover(internals, e, *source, true))
                return std::nullopt;
        } else {
            // Already as asked: the validity check still answers a
            // non-popover or one out of a document.
            PopoverCheck const check = check_popover_validity(e, e.popover_open());
            if (check.error)
                return internals.throw_dom_exception(check.error->first, check.error->second);
        }
        return js::Value::boolean(e.popover_open());
    });

    js::Object& dialog = *in.prototype("HTMLDialogElement");
    element_method(in, dialog, "show", 0,
        [](Realm::Internals& internals, dom::Element& e, Args) -> Native { return show_dialog(internals, e, false); });
    element_method(in, dialog, "showModal", 0,
        [](Realm::Internals& internals, dom::Element& e, Args) -> Native { return show_dialog(internals, e, true); });
    for (bool const asks : { false, true }) {
        element_method(in, dialog, asks ? "requestClose" : "close", 0, [asks](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            std::optional<std::string> result;
            if (!js::argument(args, 0).is_undefined()) {
                result = internals.to_utf8(args[0]);
                if (!result)
                    return std::nullopt;
            }
            if (asks)
                request_close(internals, e, result, true);
            else
                close_dialog(internals, e, result);
            return js::Value::undefined();
        });
    }
    element_accessor(
        in, dialog, "returnValue",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            auto const given = internals.dialog_results.find(&e);
            return internals.string(given == internals.dialog_results.end() ? std::string() : given->second);
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> result = internals.to_utf8(value);
            if (!result)
                return std::nullopt;
            internals.dialog_results[&e] = std::move(*result);
            return js::Value::undefined();
        });
    element_accessor(
        in, dialog, "closedBy",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            ClosedBy const by = closed_by(e);
            return internals.string(by == ClosedBy::Any ? "any" : by == ClosedBy::CloseRequest ? "closerequest" : "none");
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            set_attribute(internals, e, "closedby", std::move(*text));
            return js::Value::undefined();
        });

    // command and commandForElement (§4.10.6), and popoverTargetElement (§6.12.3).
    for (std::string_view const name : { "HTMLButtonElement", "HTMLInputElement" })
        install_element_reference(in, *in.prototype(name), "popoverTargetElement", "popovertarget");
    install_element_reference(in, *in.prototype("HTMLButtonElement"), "commandForElement", "commandfor");
    js::Object& button = *in.prototype("HTMLButtonElement");
    element_accessor(
        in, button, "command",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            std::string const written = attribute_or_empty(e, "command");
            std::string const command = ascii_lower(written);
            bool const known = command == "toggle-popover" || command == "show-popover" || command == "hide-popover" || command == "show-modal"
                || command == "close" || command == "request-close";
            return internals.string(written.starts_with("--") ? written : known ? command : std::string());
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> text = internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            set_attribute(internals, e, "command", std::move(*text));
            return js::Value::undefined();
        });
}

}
