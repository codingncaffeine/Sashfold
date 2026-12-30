#include "core/Ascii.h"
#include "core/Unicode.h"
#include "bindings/NodeSupport.h"
#include "dom/Focus.h"
#include "dom/Forms.h"

// The HTML element interfaces (HTML §4): HTMLElement itself and one
// interface per tag family, each mostly reflecting attributes; the form
// controls read their live value through the host.

#include "html/Serializer.h"
#include "ui/FieldEdit.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::bindings {

// --- Control state -----------------------------------------------------------------

namespace {

std::string default_value_of(dom::Element const& element)
{
    if (element.is_html("textarea"))
        return html::text_content(element);
    if (element.is_html("input")) {
        std::string const type = ascii_lower(attribute_or_empty(element, "type"));
        if ((type == "checkbox" || type == "radio") && !element.has_attribute("value"))
            return "on";
        if (type == "file")
            return "";
    }
    if (element.is_html("option"))
        return dom::forms::option_value(element);
    return attribute_or_empty(element, "value");
}

// The realm of the document a container shows, found through the realm of the
// container's own document rather than the realm this getter runs in, which
// for an element made in one document and inserted into another is the realm
// it was made in, not the one that lists its frame.
// Null when it shows none; a container in a document whose window has closed,
// or that its frame has gone on from, is in no frame's tree any more and
// answers null, as its navigable is destroyed with that document (HTML §7.3.1).
Realm* content_realm(Realm::Internals& internals, dom::Element const& container)
{
    Realm::Internals* const owner = internals.realm_of(container.document());
    return owner ? owner->realm.frame_realm(container) : nullptr;
}

} // namespace

// The value a control was given since its markup was read (its dirty value
// flag is true); nothing while the markup's still stands.
static std::optional<std::string> dirty_value_of(Realm::Internals& in, dom::Element const& element)
{
    if (in.hooks.control_value)
        return in.hooks.control_value(element);
    auto const it = in.fallback_values.find(&element);
    return it == in.fallback_values.end() ? std::nullopt : std::optional<std::string>(it->second);
}

static void write_dirty_value(Realm::Internals& in, dom::Element const& element, std::optional<std::string> value)
{
    if (in.hooks.set_control_value)
        in.hooks.set_control_value(element, std::move(value));
    else if (value)
        in.fallback_values[&element] = std::move(*value);
    else
        in.fallback_values.erase(&element);
}

std::string raw_control_value_of(Realm::Internals& in, dom::Element const& element)
{
    if (std::optional<std::string> value = dirty_value_of(in, element))
        return std::move(*value);
    return default_value_of(element);
}

static void forget_checked(Realm::Internals& in, dom::Element const& element);
namespace {
void record_selection(Realm::Internals&, dom::Element const&, dom::forms::TextSelection const&);
void set_checkedness(Realm::Internals&, dom::Element&, bool checked);
}

// A file input's chosen files and the version of them (the host's, else the
// realm's own), and setting them.
std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t> chosen_files_of(Realm::Internals& in, dom::Element const& e)
{
    if (in.hooks.control_files) {
        if (auto files = in.hooks.control_files(e))
            return std::move(*files);
        return {};
    }
    auto const it = in.fallback_files.find(&e);
    return it == in.fallback_files.end() ? std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t> {} : it->second;
}

void set_chosen_files_of(Realm::Internals& in, dom::Element const& e, std::vector<dom::forms::ChosenFile> files)
{
    if (in.hooks.set_control_files) {
        in.hooks.set_control_files(e, std::move(files));
    } else {
        auto& entry = in.fallback_files[&e];
        entry.first = std::move(files);
        ++entry.second;
    }
    const_cast<dom::Element&>(e).mark_style_self();
    in.realm.note_mutation();
}

// A File for a chosen file: its name, type and date now, its bytes when
// something reads them.
BlobObject* file_object_for(Realm::Internals& in, dom::forms::ChosenFile const& file)
{
    auto* const object = in.interpreter.heap().allocate<BlobObject>(in.prototype("File"));
    object->is_file = true;
    object->name = file.name;
    object->type = file.type;
    object->last_modified = file.modified * 1000.0;
    if (file.bytes)
        object->bytes() = *file.bytes;
    else
        object->back_by_file(file.path, 0, file.size, file.modified);
    return object;
}

// The same the other way: a script's File as a file a control holds.
dom::forms::ChosenFile chosen_file_for(BlobObject const& file)
{
    dom::forms::ChosenFile out;
    out.name = file.name;
    out.type = file.type;
    out.size = file.size();
    out.modified = file.last_modified / 1000.0;
    if (file.on_disk() && file.on_disk()->offset == 0) {
        out.path = file.on_disk()->path;
        out.modified = file.on_disk()->modified;
    } else {
        out.bytes = std::make_shared<std::vector<std::uint8_t> const>(file.bytes());
    }
    return out;
}

// A file input's FileList: the same one until the choice changes.
js::ArrayObject* file_list_of(Realm::Internals& in, dom::Element& e)
{
    auto const [chosen, version] = chosen_files_of(in, e);
    NodeWrapper& wrapper = wrapper_for(in, e);
    if (js::Object* const kept = wrapper.same_object("files")) {
        auto const at = in.files_list_version.find(&e);
        if (at != in.files_list_version.end() && at->second == version)
            return static_cast<js::ArrayObject*>(kept);
    }
    js::Interpreter::Roots const roots(in.interpreter);
    js::ArrayObject* const list = in.interpreter.new_array();
    in.interpreter.root(js::Value::object(list));
    list->set_prototype(in.prototype("FileList"));
    for (dom::forms::ChosenFile const& file : chosen)
        list->push(js::Value::object(file_object_for(in, file)));
    wrapper.keep_same_object("files", list);
    in.files_list_version[&e] = version;
    return list;
}

// What the reader or a script said of an option, or of a select left with
// nothing selected (dom::forms::LiveChoice).
std::optional<bool> dirty_checked_of(Realm::Internals& in, dom::Element const& element)
{
    if (in.hooks.control_checked)
        return in.hooks.control_checked(element);
    auto const it = in.fallback_checked.find(&element);
    return it == in.fallback_checked.end() ? std::nullopt : std::optional<bool>(it->second);
}

std::vector<dom::Element const*> selected_options_of(Realm::Internals& in, dom::Element const& select)
{
    return dom::forms::selected_options(select, [&in](dom::Element const& e) { return dirty_checked_of(in, e); });
}

static void write_choice(Realm::Internals& in, dom::Element const& select, std::vector<dom::Element const*> const& chosen)
{
    for (auto const& [element, state] :
        dom::forms::choose_options(select, chosen, [&in](dom::Element const& e) { return dirty_checked_of(in, e); }))
        set_control_checked_of(in, *element, state);
}

// The API value: an input's sanitized as its type has it (§4.10.5.1), a
// textarea's with its newlines made LF (§4.10.11).
std::string control_value_of(Realm::Internals& in, dom::Element const& element)
{
    if (element.is_html("select")) {
        std::vector<dom::Element const*> const selected = selected_options_of(in, element);
        return selected.empty() ? std::string() : dom::forms::option_value(*selected.front());
    }
    if (element.is_html("input")) {
        std::string const type = dom::forms::input_type(element);
        switch (dom::forms::value_mode(type)) {
        case dom::forms::ValueMode::Value:
            if (type == "email")
                return dom::forms::email_in_ascii(dom::forms::sanitize_value(element, type, raw_control_value_of(in, element)));
            return dom::forms::sanitize_value(element, type, raw_control_value_of(in, element));
        case dom::forms::ValueMode::Filename:
            return "";
        default:
            return default_value_of(element);
        }
    }
    std::string value = raw_control_value_of(in, element);
    if (element.is_html("textarea"))
        return dom::forms::normalize_newlines(std::move(value));
    return value;
}

void set_control_value_of(Realm::Internals& in, dom::Element const& element, std::string value)
{
    if (element.is_html("select")) {
        // The first option with that value, and no other; none when no
        // option has it (§4.10.7).
        std::vector<dom::Element const*> chosen;
        for (dom::Element const* const option : dom::forms::select_options(element)) {
            if (dom::forms::option_value(*option) == value) {
                chosen.push_back(option);
                break;
            }
        }
        write_choice(in, element, chosen);
        return;
    }
    if (element.is_html("input")) {
        std::string const type = dom::forms::input_type(element);
        dom::forms::ValueMode const mode = dom::forms::value_mode(type);
        if (mode == dom::forms::ValueMode::Default || mode == dom::forms::ValueMode::DefaultOn) {
            set_attribute(in, const_cast<dom::Element&>(element), "value", std::move(value));
            return;
        }
        value = dom::forms::sanitize_value(element, type, std::move(value));
    }
    // A value that differs from the one there was (as sanitized) puts the
    // caret at its end, the direction reset (§4.10.5.4, the value setter).
    bool const selectable = dom::forms::select_applies(element);
    std::string const before = selectable ? control_value_of(in, element) : std::string();
    write_dirty_value(in, element, std::move(value));
    if (selectable) {
        std::string const after = control_value_of(in, element);
        if (after != before) {
            dom::forms::TextSelection end;
            end.start = end.end = decode_utf8(after, true).size();
            record_selection(in, element, end);
        }
    }
    // :placeholder-shown and the validity states read it.
    const_cast<dom::Element&>(element).mark_style_self();
    in.realm.note_mutation();
}

bool control_checked_of(Realm::Internals& in, dom::Element const& element)
{
    return dirty_checked_of(in, element).value_or(element.has_attribute("checked"));
}

// Back to what the markup says.
static void forget_checked(Realm::Internals& in, dom::Element const& element)
{
    if (in.hooks.set_control_checked)
        in.hooks.set_control_checked(element, std::nullopt);
    else
        in.fallback_checked.erase(&element);
    const_cast<dom::Element&>(element).mark_style_self();
    in.realm.note_mutation();
}

void set_control_checked_of(Realm::Internals& in, dom::Element const& element, bool checked)
{
    if (in.hooks.set_control_checked)
        in.hooks.set_control_checked(element, checked);
    else
        in.fallback_checked[&element] = checked;
    const_cast<dom::Element&>(element).mark_style_self(); // :checked reads it
    in.realm.note_mutation();
}

// What the attributes of a control change of its state (§4.10.5, §4.10.10):
// an input whose type was changed keeps its value the new type's way, and an
// option newly marked selected is the select's choice.
void control_attribute_changed(Realm::Internals& in, dom::Element& element, std::string_view name, std::optional<std::string> const& old_value)
{
    using dom::forms::ValueMode;
    // How far a bar goes, and whether a meter's is good, is in its style.
    if (element.is_html("meter") || element.is_html("progress")) {
        element.mark_style_self();
        return;
    }
    if (name == "type" && element.is_html("input")) {
        std::string const type = dom::forms::input_type(element);
        std::string const before = dom::forms::input_type_of(old_value ? *old_value : std::string());
        if (type == before)
            return;
        ValueMode const was = dom::forms::value_mode(before);
        ValueMode const now = dom::forms::value_mode(type);
        std::optional<std::string> const dirty = dirty_value_of(in, element);
        if (was == ValueMode::Value && now != ValueMode::Value && now != ValueMode::Filename) {
            std::string value = dom::forms::sanitize_value(element, before, dirty ? *dirty : default_value_of(element));
            write_dirty_value(in, element, std::nullopt);
            if (!value.empty())
                set_attribute(in, element, "value", std::move(value));
        } else if (was != ValueMode::Value || now == ValueMode::Filename) {
            write_dirty_value(in, element, std::nullopt);
        } else if (dirty) {
            write_dirty_value(in, element, dom::forms::sanitize_value(element, type, dom::forms::sanitize_value(element, before, *dirty)));
        }
        if (!dom::forms::select_applies_to_type(before) && dom::forms::select_applies_to_type(type))
            record_selection(in, element, {});
        if (type == "radio" && control_checked_of(in, element))
            set_checkedness(in, element, true);
        element.mark_style_self();
        in.realm.note_mutation();
        return;
    }
    if (name == "selected" && element.is_html("option") && !old_value && element.has_attribute("selected")) {
        dom::Element const* const select = dom::forms::select_of(element);
        if (select && !select->has_attribute("multiple") && !dirty_checked_of(in, element)) {
            for (dom::Element const* const other : dom::forms::select_options(*select)) {
                if (other != &element && dirty_checked_of(in, *other).value_or(other->has_attribute("selected")))
                    set_control_checked_of(in, *other, false);
            }
        }
        return;
    }
    if (name == "checked" && element.is_html("input") && !old_value && !dirty_checked_of(in, element) && element.has_attribute("checked")
        && dom::forms::input_type(element) == "radio") {
        // The one just marked is the group's.
        dom::forms::each_in_radio_group(element, [&](dom::Element const& other) {
            if (&other != &element && control_checked_of(in, other))
                set_control_checked_of(in, other, false);
        });
    }
}

// The cloning steps of the controls (§4.10.5, §4.10.11): a copy has the
// value and the checkedness the original has now.
void copy_control_state(Realm::Internals& in, dom::Element const& source, dom::Element& clone)
{
    bool const input = source.is_html("input");
    if (!input && !source.is_html("textarea"))
        return;
    if (std::optional<std::string> value = dirty_value_of(in, source))
        write_dirty_value(in, clone, std::move(value));
    if (!input)
        return;
    if (std::optional<bool> const checked = dirty_checked_of(in, source))
        set_control_checked_of(in, clone, *checked);
    if (source.document().indeterminate.contains(&source))
        clone.document().indeterminate.insert(&clone);
}

// --- Focus (HTML §6.6) ---------------------------------------------------------------
//
// A page and its frames have one focused element between them. The host
// keeps it (hooks.focus, hooks.focused: the shell's, across its frames);
// where it keeps none — the test runners — each realm of the frame tree
// holds its own document's and the tree's focus is the one that is set.

namespace {

Realm::Internals& top_internals(Realm::Internals& in)
{
    Realm::Internals* at = &in;
    while (at->parent_realm)
        at = at->parent_realm;
    return *at;
}

template<typename Visit>
void each_realm_in_tree(Realm::Internals& root, Visit const& visit)
{
    visit(root);
    for (ChildFrame& child : root.child_frames) {
        if (child.realm)
            each_realm_in_tree(child.realm->internals(), visit);
    }
}

} // namespace

// The realm of the frame tree whose document this is; null for none.
Realm::Internals* realm_of_document(Realm::Internals& in, dom::Document const& document)
{
    Realm::Internals* found = nullptr;
    each_realm_in_tree(top_internals(in), [&](Realm::Internals& realm) {
        if (!found && realm.document == &document)
            found = &realm;
    });
    return found;
}

namespace {

// The container in `in`'s document of the frame that holds `document`, at
// any depth below; null when the document is no frame's under it.
dom::Element const* container_holding(Realm::Internals& in, dom::Document const& document)
{
    for (ChildFrame& child : in.child_frames) {
        if (!child.realm)
            continue;
        Realm::Internals& inner = child.realm->internals();
        if (inner.document == &document || container_holding(inner, document))
            return child.container;
    }
    return nullptr;
}

void record_focus(Realm::Internals& in, dom::Element const* element)
{
    // The page's host keeps the focus of its frames too: a frame's realm
    // has no hooks of its own for it.
    if (Realm::Internals& top = top_internals(in); top.hooks.focus) {
        top.hooks.focus(element);
        return;
    }
    each_realm_in_tree(top_internals(in), [](Realm::Internals& realm) { realm.fallback_focus = nullptr; });
    if (element) {
        Realm::Internals* const owner = realm_of_document(in, element->document());
        Realm::Internals& realm = owner ? *owner : in;
        realm.fallback_focus = element;
        // An editing host that takes the focus has the caret: at the start
        // of its text when the selection is not in it already (what the
        // window does for its own, HTML §6.6.3's focusing steps).
        auto& host = const_cast<dom::Element&>(*element);
        if (realm.realm.editing_host(host) == &host && !realm.design_mode) {
            std::optional<Realm::SelectionPoints> const points = realm.realm.selection();
            bool inside = false;
            for (dom::Node const* at = points ? points->focus : nullptr; at; at = at->parent())
                inside = inside || at == &host;
            if (!inside) {
                dom::Node* first = &host;
                while (!first->children().empty() && !first->is_text())
                    first = first->children().front();
                if (!first->is_text())
                    first = &host;
                realm.realm.set_selection(*first, 0, *first, 0);
            }
        }
    }
}

// A FocusEvent at an element (UI Events §5.2): composed, so a host hears
// of the focus of the field inside its shadow tree; blur and focus do not
// bubble, focusin and focusout do; the relatedTarget is the element the
// focus came from or goes to, retargeted on the way as dispatch does.
void fire_focus_event(Realm::Internals& in, dom::Element const& target, std::string_view type, dom::Element const* related)
{
    Realm::Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    bool const bubbles = type == "focusin" || type == "focusout";
    EventObject* const event = in.new_event("FocusEvent", type, bubbles, false);
    in.interpreter.root(js::Value::object(event));
    event->composed = true;
    event->is_trusted = true;
    event->related_target = related ? js::Value::object(in.wrap(const_cast<dom::Element&>(*related))) : js::Value::null();
    in.dispatch(*event, in.wrap(const_cast<dom::Element&>(target)));
}

// What the focus rules ask of the frame tree `in` is in: each element's
// style through its own realm's hooks, the boxes that scroll, the frames'
// documents and containers.
dom::focus::Environment focus_environment(Realm::Internals& in)
{
    dom::focus::Environment env;
    Realm::Internals* const top = &top_internals(in);
    env.facts = [top](dom::Element const& element) {
        dom::focus::ElementFacts facts;
        Realm::Internals* const owner = realm_of_document(*top, element.document());
        if (!owner || !owner->hooks.computed_style) {
            // No style to ask: the markup's own say, as dom::focus reads it.
            if (dom::Attr const* const hidden = element.find_attribute("hidden"))
                facts.display_none = !sashfold::ascii_ci_equals(hidden->value, "until-found");
            facts.display_contents = element.is_html("slot");
            return facts;
        }
        css::ComputedStyle const* const style = owner->hooks.computed_style(element);
        if (!style)
            return facts;
        facts.display_none = style->display == css::Display::None;
        facts.display_contents = style->display == css::Display::Contents;
        facts.visible = style->visibility == css::Visibility::Visible;
        facts.inert = style->inert;
        // A document in design mode is edited as its body (else its root).
        if (owner->design_mode && owner->document && (element.is_html("body") || element.is_html("html"))) {
            dom::Element const* const body = body_element(*owner->document);
            facts.editing_host = &element == (body ? body : document_element(*owner->document));
        }
        auto const reachable = [](css::Overflow overflow) { return overflow == css::Overflow::Auto || overflow == css::Overflow::Scroll; };
        if ((reachable(style->overflow_x) || reachable(style->overflow_y)) && owner->hooks.element_scroll
            && !element.is_html("html") && !element.is_html("body")) {
            std::optional<ElementScroll> const scroll = owner->hooks.element_scroll(element);
            facts.scrollable = scroll && scroll->scrolls
                && ((scroll->range_y > scroll->least_y && reachable(style->overflow_y)) || (scroll->range_x > scroll->least_x && reachable(style->overflow_x)));
        }
        return facts;
    };
    env.content_document = [top](dom::Element const& container) -> dom::Document const* {
        dom::Document const* found = nullptr;
        each_realm_in_tree(*top, [&](Realm::Internals& realm) {
            for (ChildFrame& child : realm.child_frames) {
                if (child.container == &container && child.realm)
                    found = child.realm->internals().document;
            }
        });
        return found;
    };
    env.container_of = [top](dom::Document const& document) -> dom::Element const* {
        dom::Element const* found = nullptr;
        each_realm_in_tree(*top, [&](Realm::Internals& realm) {
            for (ChildFrame& child : realm.child_frames) {
                if (child.realm && child.realm->internals().document == &document)
                    found = child.container;
            }
        });
        return found;
    };
    return env;
}

// :focus, :focus-within and :focus-visible follow the focus in the document
// it is in, and up the frame tree each frame's container is its document's
// focused element (HTML §6.6.1, the focus chain: activeElement, and
// :focus-within on the iframe). The documents of the old chain let go first.
void set_focus_chain(Realm::Internals& in, dom::Element const* previous, dom::Element const* element, bool visible)
{
    dom::focus::Environment const env = focus_environment(in);
    for (dom::Element const* at = previous; at; at = env.container_of(at->document()))
        const_cast<dom::Document&>(at->document()).set_focused(nullptr, false);
    bool shown = visible;
    for (dom::Element const* at = element; at; at = env.container_of(at->document())) {
        const_cast<dom::Document&>(at->document()).set_focused(at, shown);
        shown = false; // a container is focused, not shown
    }
}

// Whether an element takes typed text: what :focus-visible shows even when
// the pointer gave the focus (the heuristic Blink and Gecko share).
bool takes_text_input(dom::Element const& element)
{
    if (element.is_html("textarea") || element.is_html("select"))
        return true;
    if (element.is_html("input")) {
        std::string const type = dom::forms::input_type(element);
        return type != "checkbox" && type != "radio" && type != "submit" && type != "reset" && type != "button"
            && type != "image" && type != "file" && type != "color" && type != "range" && type != "hidden";
    }
    return dom::forms::editing_host_editable(element);
}

}

dom::Element const* focused_element(Realm::Internals& in)
{
    dom::Element const* focused = nullptr;
    if (Realm::Internals& top = top_internals(in); top.hooks.focused) {
        focused = top.hooks.focused();
    } else {
        each_realm_in_tree(top_internals(in), [&](Realm::Internals& realm) {
            if (!focused && realm.fallback_focus)
                focused = realm.fallback_focus;
        });
    }
    // The focused element taken out of its document: its document's
    // viewport has the focus now, and no event says so (HTML §4.2.?, the
    // node removing steps: "set the focused area to the viewport").
    if (focused && !focused->is_connected()) {
        record_focus(in, nullptr);
        return nullptr;
    }
    return focused;
}

dom::Element const* active_element(Realm::Internals& in)
{
    dom::Element const* focused = focused_element(in);
    if (!focused || !in.document)
        return nullptr;
    // In a frame's document below this one: the frame's container here.
    if (&focused->document() != in.document) {
        focused = container_holding(in, focused->document());
        if (!focused)
            return nullptr;
    }
    // Retargeted against the document: an element of a shadow tree is seen
    // as the host of the outermost tree it is in (DOM §4.2.2 "retarget").
    while (focused->root().is_shadow_root())
        focused = &static_cast<dom::ShadowRoot const&>(focused->root()).host();
    return focused;
}

bool document_has_focus(Realm::Internals& in)
{
    dom::Element const* const focused = focused_element(in);
    if (!focused)
        return in.parent_realm == nullptr; // the page's viewport has it
    if (&focused->document() == in.document)
        return true;
    return in.document && container_holding(in, focused->document()) != nullptr;
}

bool is_focusable(Realm::Internals& in, dom::Element const& element)
{
    return dom::focus::is_focusable_area(element, focus_environment(in));
}

void move_focus(Realm::Internals& in, dom::Element const* element)
{
    FocusOptions options;
    options.prevent_scroll = true;
    move_focus(in, element, options);
}

void move_focus(Realm::Internals& in, dom::Element const* element, FocusOptions const& options)
{
    dom::Element const* const previous = focused_element(in);
    if (previous == element)
        return;
    // A focus a script gives shows itself after a key, on a field that
    // takes text, and when the focus it replaces was shown; told outright
    // by focus({focusVisible}) (HTML §6.6.4, the heuristic both engines use).
    bool visible = false;
    if (element) {
        if (options.focus_visible)
            visible = *options.focus_visible;
        else
            visible = in.keyboard_modality || takes_text_input(*element)
                || (previous && previous->document().focused() == previous && previous->document().focus_visible());
    }
    // The page is drawn again whoever moved the focus: :focus restyles and
    // a field lays out its caret (a timer's focus() has no input event
    // behind it to ask for a picture).
    in.realm.note_mutation();
    // The focus update steps (HTML §6.6.4): the old chain is unfocused and
    // hears blur and focusout — the document's focused area its viewport
    // meanwhile, so activeElement is the body there, as in both engines —
    // then the new chain is focused and hears focus and focusin. A listener
    // that moves the focus in between has the last word.
    top_internals(in).focus_start = nullptr;
    if (previous) {
        // A field the reader typed into is committed as it loses the focus:
        // its change comes before its blur (HTML §6.6.4 "unfocusing steps").
        if (Realm::Internals* const typed = realm_of_document(in, previous->document()); (typed ? typed : &in)->typed_control == previous) {
            (typed ? typed : &in)->realm.commit_text_control();
            if (focused_element(in) != previous)
                return;
        }
        record_focus(in, nullptr);
        set_focus_chain(in, previous, nullptr, false);
        if (in.document)
            in.document->set_focused(nullptr, false);
        fire_blur_events(in, *previous, element);
        if (focused_element(in) != nullptr)
            return;
    }
    if (!element)
        return;
    record_focus(in, element);
    set_focus_chain(in, nullptr, element, visible);
    fire_focus_in_events(in, *element, previous);
    // Brought into view, to the nearest edge, unless asked not to be.
    if (!options.prevent_scroll && focused_element(in) == element) {
        Realm::Internals* const owner = realm_of_document(in, element->document());
        scroll_into_view_nearest(owner ? *owner : in, const_cast<dom::Element&>(*element));
    }
}

// The events of a move of the focus (HTML §6.6.4 "focus update steps", in
// the order both engines fire them): blur then focusout at the element
// that had it, focus then focusin at the one that has it, each in its own
// document's realm, the relatedTarget the other element where both are in
// one document, null across documents.
void fire_blur_events(Realm::Internals& in, dom::Element const& previous, dom::Element const* next)
{
    bool const same_document = next && &previous.document() == &next->document();
    Realm::Internals* const owner = realm_of_document(in, previous.document());
    if (!owner && &previous.document() != in.document)
        return;
    Realm::Internals& realm = owner ? *owner : in;
    fire_focus_event(realm, previous, "blur", same_document ? next : nullptr);
    fire_focus_event(realm, previous, "focusout", same_document ? next : nullptr);
}

void fire_focus_in_events(Realm::Internals& in, dom::Element const& element, dom::Element const* previous)
{
    bool const same_document = previous && &previous->document() == &element.document();
    Realm::Internals* const owner = realm_of_document(in, element.document());
    if (!owner && &element.document() != in.document)
        return;
    Realm::Internals& realm = owner ? *owner : in;
    fire_focus_event(realm, element, "focus", same_document ? previous : nullptr);
    fire_focus_event(realm, element, "focusin", same_document ? previous : nullptr);
}

void fire_focus_events(Realm::Internals& in, dom::Element const* previous, dom::Element const* element)
{
    if (previous)
        fire_blur_events(in, *previous, element);
    if (element && (!previous || focused_element(in) == element))
        fire_focus_in_events(in, *element, previous);
}

bool focus_fixup(Realm::Internals& in)
{
    // The focus fixup rule (HTML §6.6.4), at the rendering update: a
    // focused element of this document that is no longer a focusable area —
    // disabled, hidden, its tabindex taken away — gives the focus back to
    // the viewport, with the events of a blur. Tab goes on from where it
    // was, as both engines keep it.
    dom::Element const* const focused = focused_element(in);
    if (!focused || &focused->document() != in.document || is_focusable(in, *focused))
        return false;
    move_focus(in, nullptr);
    if (!focused_element(in) && !in.parent_realm)
        in.focus_start = focused;
    return true;
}

void sequential_focus(Realm::Internals& in, bool backward)
{
    Realm::Internals& top = top_internals(in);
    if (!top.document)
        return;
    dom::focus::Environment const env = focus_environment(top);
    // From the starting point while it stands in the page (a fixup left the
    // focus there), else from the focus.
    dom::Node const* from = top.focus_start;
    if (from && !from->is_connected())
        from = nullptr;
    if (!from)
        from = focused_element(top);
    dom::Element const* const next = dom::focus::sequential_next(*top.document, from, backward, env);
    top.focus_start = nullptr;
    FocusOptions options;
    options.focus_visible = true;
    // Past the last stop the focus leaves the document; the next Tab comes
    // back in at its first.
    move_focus(top, next, options);
}

// --- Autofocus (HTML §6.6.7) ------------------------------------------------------------

namespace {

bool has_autofocus_inside(dom::Node const& node)
{
    if (node.is_element() && static_cast<dom::Element const&>(node).has_attribute("autofocus"))
        return true;
    for (dom::Node const* child : node.children()) {
        if (has_autofocus_inside(*child))
            return true;
    }
    return false;
}

// A focusable area as autofocus needs one: a control that is not disabled,
// a link, an editing host or an element with a tabindex — and rendered.
bool autofocus_target(Realm::Internals& in, dom::Element const& element)
{
    if (!element.is_connected() || &element.root() != in.document)
        return false;
    bool const control = element.is_html("input") || element.is_html("textarea") || element.is_html("select") || element.is_html("button");
    if (control && element.has_attribute("disabled"))
        return false;
    if (element.is_html("input")) {
        if (dom::Attr const* type = element.find_attribute("type"); type && sashfold::ascii_ci_equals(type->value, "hidden"))
            return false;
    }
    bool const focusable = control || (element.is_html("a") && element.has_attribute("href")) || element.has_attribute("tabindex")
        || element.is_html("iframe") || element.is_html("summary")
        || (element.has_attribute("contenteditable") && !sashfold::ascii_ci_equals(element.find_attribute("contenteditable")->value, "false"));
    if (!focusable)
        return false;
    // Being rendered: no box for it or an ancestor of display: none.
    if (!in.hooks.computed_style)
        return true;
    for (dom::Node const* at = &element; at && at->is_element(); at = at->parent()) {
        css::ComputedStyle const* const style = in.hooks.computed_style(static_cast<dom::Element const&>(*at));
        if (!style || style->display == css::Display::None)
            return false;
    }
    css::ComputedStyle const* const own = in.hooks.computed_style(element);
    return own && own->visibility == css::Visibility::Visible;
}

void collect_autofocus(dom::Node const& node, std::vector<dom::Element const*>& out)
{
    if (node.is_element() && static_cast<dom::Element const&>(node).has_attribute("autofocus"))
        out.push_back(static_cast<dom::Element const*>(&node));
    for (dom::Node const* child : node.children())
        collect_autofocus(*child, out);
}

}

void note_autofocus_candidates(Realm::Internals& in, dom::Node const& inserted)
{
    if (!in.autofocus_processed && !in.parent_realm && has_autofocus_inside(inserted))
        in.autofocus_pending = true;
}

bool flush_autofocus_candidates(Realm::Internals& in)
{
    // Only a page's own document: a frame's autofocus is not taken here.
    if (in.autofocus_processed || in.parent_realm || !in.document)
        return false;
    // While the parser is adding to the tree, what it added is looked at
    // (and the whole tree at the first look: a short page is parsed whole
    // before its first turn).
    if ((in.ready_state != "complete" || in.autofocus_tree_seen == 0) && in.document->tree_version() != in.autofocus_tree_seen) {
        in.autofocus_tree_seen = in.document->tree_version();
        in.autofocus_pending = true;
    }
    if (!in.autofocus_pending)
        return false;
    in.autofocus_pending = false;
    // Something has the focus already (the reader clicked, a script
    // focused): the candidates go, and so does the chance.
    if (focused_element(in) != nullptr) {
        in.autofocus_processed = true;
        return false;
    }
    std::vector<dom::Element const*> candidates;
    collect_autofocus(*in.document, candidates);
    for (dom::Element const* candidate : candidates) {
        if (!in.autofocus_tried.insert(candidate).second)
            continue;
        if (!autofocus_target(in, *candidate))
            continue;
        in.autofocus_processed = true;
        in.autofocus_tried.clear();
        move_focus(in, candidate);
        return true;
    }
    return false;
}

namespace {

// The decode() calls made while an <img>'s picture was on its way.
class DecodeRequestsObject final : public js::Object {
public:
    DecodeRequestsObject()
        : Object(nullptr, Class::Host)
    {
    }
    std::vector<js::PromiseCapability> waiting;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        for (js::PromiseCapability const& capability : waiting) {
            tracer.visit(capability.promise);
            tracer.visit(capability.resolve);
            tracer.visit(capability.reject);
        }
    }
};

}

void settle_image_decodes(Realm::Internals& in, js::Value const& image, bool available)
{
    NodeWrapper* const wrapper = in.wrapper_of(image);
    auto* const requests = wrapper ? static_cast<DecodeRequestsObject*>(wrapper->same_object("decode requests")) : nullptr;
    if (requests == nullptr || requests->waiting.empty())
        return;
    js::Interpreter& interp = in.interpreter;
    js::Interpreter::Roots const roots(interp);
    interp.root(js::Value::object(requests));
    std::vector<js::PromiseCapability> const waiting = std::move(requests->waiting);
    requests->waiting.clear();
    for (js::PromiseCapability const& capability : waiting) {
        interp.root(capability.promise);
        interp.root(capability.resolve);
        interp.root(capability.reject);
    }
    js::Value const failure = available ? js::Value::undefined() : interp.root(dom_exception_value(in, "EncodingError", "The source image cannot be decoded."));
    for (js::PromiseCapability const& capability : waiting) {
        js::Value const argument[1] = { failure };
        static_cast<void>(interp.call(available ? capability.resolve : capability.reject, js::Value::undefined(), argument));
    }
}

namespace {

// --- Helpers ---------------------------------------------------------------------------

std::optional<std::string> string_of(Realm::Internals& in, js::Value const& value)
{
    return in.to_utf8(value);
}

// The parts of a URL-valued element (a, area): protocol, host, ...
void install_url_parts(Realm::Internals& in, js::Object& proto)
{
    auto const part = [](std::string_view which) {
        return [which](Realm::Internals& internals, dom::Element& e) -> Native {
            dom::Attr const* href = e.find_attribute("href");
            std::optional<net::Url> const url = href ? net::parse_url(href->value, &internals.base_url()) : std::nullopt;
            if (!url)
                return internals.string("");
            if (which == "protocol")
                return internals.string(url->protocol());
            if (which == "username")
                return internals.string(url->username);
            if (which == "password")
                return internals.string(url->password);
            if (which == "host")
                return internals.string(url->host_with_port());
            if (which == "hostname")
                return internals.string(url->serialize_host());
            if (which == "port")
                return internals.string(url->port_string());
            if (which == "pathname")
                return internals.string(url->serialize_path());
            if (which == "search")
                return internals.string(url->search());
            if (which == "hash")
                return internals.string(url->hash());
            if (which == "origin")
                return internals.string(url_origin_text(internals, *url));
            return internals.string(url->serialize());
        };
    };
    // Setting a part (HTML §4.6.3 HTMLHyperlinkElementUtils) sets it on the
    // href's URL and writes the URL back to the attribute; an href that is
    // missing or no URL takes nothing.
    for (std::string_view const name : { "protocol", "username", "password", "host", "hostname", "port", "pathname", "search", "hash" }) {
        element_accessor(
            in, proto, name, part(name), [name = std::string(name)](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> const text = internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                dom::Attr const* href = e.find_attribute("href");
                std::optional<net::Url> url = href ? net::parse_url(href->value, &internals.base_url()) : std::nullopt;
                if (!url)
                    return js::Value::undefined();
                if (apply_url_part(*url, name, *text))
                    set_attribute(internals, e, "href", url->serialize());
                return js::Value::undefined();
            });
    }
    element_getter(in, proto, "origin", part("origin"));
    element_method(in, proto, "toString", 0, [part](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return part("href")(internals, e);
    });
}

// A labelable element (§4.10.2).
bool is_labelable(dom::Element const& element)
{
    if (element.is_html("input"))
        return dom::forms::input_type(element) != "hidden";
    return element.is_html("button") || element.is_html("meter") || element.is_html("output") || element.is_html("progress")
        || element.is_html("select") || element.is_html("textarea") || element.document().form_associated_custom.contains(&element);
}

// A label's labeled control (§4.10.4): the element its for attribute names,
// when that is labelable, else the first labelable element inside it.
dom::Element* labeled_control(Realm::Internals&, dom::Element& label)
{
    if (dom::Attr const* const target = label.find_attribute("for")) {
        if (target->value.empty())
            return nullptr;
        dom::Element* const named = element_by_id(label.root(), target->value);
        return named != nullptr && is_labelable(*named) ? named : nullptr;
    }
    std::vector<dom::Node*> descendants;
    collect_descendants(label, descendants);
    for (dom::Node* node : descendants) {
        if (node->is_element() && is_labelable(static_cast<dom::Element&>(*node)))
            return static_cast<dom::Element*>(node);
    }
    return nullptr;
}

// The label elements whose labeled control an element is, in its tree, in
// tree order.
void collect_labels(Realm::Internals& internals, dom::Node& control, std::vector<dom::Node*>& out)
{
    std::vector<dom::Node*> descendants;
    descendants.push_back(&control.root()); // (a tree out of the document may be a label itself)
    collect_descendants(control.root(), descendants);
    for (dom::Node* node : descendants) {
        if (node->is_element() && static_cast<dom::Element*>(node)->is_html("label")
            && labeled_control(internals, static_cast<dom::Element&>(*node)) == &control)
            out.push_back(node);
    }
}

// labels: live, the same NodeList each time; null for an element no label
// can be for (a hidden input).
js::Value labels_for(Realm::Internals& internals, dom::Element& e)
{
    if (!is_labelable(e))
        return js::Value::null();
    return same_live_collection(internals, e, "labels", "NodeList", collect_labels, true, Naming::None);
}

void install_labels(Realm::Internals& in, js::Object& proto)
{
    element_getter(in, proto, "labels", [](Realm::Internals& internals, dom::Element& e) -> Native { return labels_for(internals, e); });
}

// What a control's autocomplete attribute asks of autofill, as its property
// says it (§4.10.18.7.3's IDL-exposed autofill value): nothing for a list of
// words that is not one the standard has.
std::string autofill_said(dom::Element const& control)
{
    enum class Kind : std::uint8_t { Off, On, Normal, Contact, Credential };
    auto const kind_of = [](std::string_view word) -> std::optional<Kind> {
        static constexpr std::string_view normal[] = { "name", "honorific-prefix", "given-name", "additional-name", "family-name",
            "honorific-suffix", "nickname", "username", "new-password", "current-password", "one-time-code", "organization-title",
            "organization", "street-address", "address-line1", "address-line2", "address-line3", "address-level4", "address-level3",
            "address-level2", "address-level1", "country", "country-name", "postal-code", "cc-name", "cc-given-name", "cc-additional-name",
            "cc-family-name", "cc-number", "cc-exp", "cc-exp-month", "cc-exp-year", "cc-csc", "cc-type", "transaction-currency",
            "transaction-amount", "language", "bday", "bday-day", "bday-month", "bday-year", "sex", "url", "photo" };
        static constexpr std::string_view contact[] = { "tel", "tel-country-code", "tel-national", "tel-area-code", "tel-local",
            "tel-local-prefix", "tel-local-suffix", "tel-extension", "email", "impp" };
        if (word == "off")
            return Kind::Off;
        if (word == "on")
            return Kind::On;
        if (word == "webauthn")
            return Kind::Credential;
        if (std::find(std::begin(normal), std::end(normal), word) != std::end(normal))
            return Kind::Normal;
        if (std::find(std::begin(contact), std::end(contact), word) != std::end(contact))
            return Kind::Contact;
        return std::nullopt;
    };
    std::vector<std::string> words;
    std::string word;
    for (char const c : dom::forms::attribute_lower(control, "autocomplete") + " ") {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\f' && c != '\r')
            word += c;
        else if (!word.empty())
            words.push_back(std::exchange(word, {}));
    }
    if (words.empty())
        return {};
    std::size_t at = words.size() - 1;
    std::optional<Kind> kind = kind_of(words[at]);
    if (!kind)
        return {};
    if (*kind == Kind::Off || *kind == Kind::On)
        return words.size() == 1 && !(control.is_html("input") && dom::forms::input_type(control) == "hidden") ? words[0] : std::string();
    std::string said = words[at];
    if (*kind == Kind::Credential) {
        if (words.size() > 5)
            return {};
        if (at == 0)
            return said;
        kind = kind_of(words[--at]);
        if (!kind || (*kind != Kind::Normal && *kind != Kind::Contact))
            return {};
        said = words[at] + " " + said;
    }
    if (at + 1 > (*kind == Kind::Contact ? 4U : 3U))
        return {};
    if (at > 0 && *kind == Kind::Contact) {
        std::string const& before = words[at - 1];
        if (before == "home" || before == "work" || before == "mobile" || before == "fax" || before == "pager") {
            said = before + " " + said;
            --at;
        }
    }
    if (at > 0 && (words[at - 1] == "shipping" || words[at - 1] == "billing"))
        said = words[--at] + " " + said;
    if (at > 0 && words[at - 1].starts_with("section-"))
        said = words[--at] + " " + said;
    return at == 0 ? said : std::string();
}

// form, validity and the validation methods every control carries.
// What every form-associated element has; `labelable` is false for the
// ones no label can be for (a fieldset), which have no labels.
// A ValidityState: the flags of its element, read when asked (they follow
// the value), from the one model the selectors read too (dom/Forms).
class ValidityStateObject final : public ElementBackedObject {
public:
    using ElementBackedObject::ElementBackedObject;
};

// willValidate: a candidate for constraint validation not barred by a
// datalist ancestor (§4.10.8).
bool will_validate(dom::Element const& element)
{
    if (!dom::forms::validation_candidate(element))
        return false;
    for (dom::Node const* node = element.parent(); node; node = node->parent()) {
        if (node->is_element() && static_cast<dom::Element const*>(node)->is_html("datalist"))
            return false;
    }
    return true;
}

// checkValidity's steps for one element: a candidate that is not valid
// gets an invalid event, cancelable and not bubbling, and answers false.
bool check_one(Realm::Internals& in, dom::Element& element)
{
    if (!will_validate(element) || dom::forms::validity_state(element).valid())
        return true;
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* event = in.new_event("Event", "invalid", false, true);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    in.dispatch(*event, in.wrap(element));
    return false;
}

void install_form_control_common(Realm::Internals& in, js::Object& proto, bool labelable = true)
{
    element_getter(in, proto, "form", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return internals.realm.wrap_or_null(form_owner_of(internals, e));
    });
    // The constraint validation API (§4.10.20.3), over dom/Forms' model.
    element_getter(in, proto, "validity", [](Realm::Internals& internals, dom::Element& e) -> Native {
        js::Interpreter::Roots const roots(internals.interpreter);
        NodeWrapper& wrapper = wrapper_for(internals, e);
        internals.interpreter.root(js::Value::object(&wrapper));
        if (js::Object* const kept = wrapper.same_object("validity"))
            return js::Value::object(kept);
        js::Object* const made = internals.interpreter.heap().allocate<ValidityStateObject>(wrapper.realm().internals().prototype("ValidityState"), &wrapper);
        wrapper.keep_same_object("validity", made);
        return js::Value::object(made);
    });
    element_getter(in, proto, "validationMessage", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return internals.string(will_validate(e) ? dom::forms::validation_message(e) : std::string());
    });
    element_getter(in, proto, "willValidate", [](Realm::Internals&, dom::Element& e) -> Native { return js::Value::boolean(will_validate(e)); });
    for (std::string_view const name : { "checkValidity", "reportValidity" }) {
        element_method(in, proto, name, 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            return js::Value::boolean(check_one(internals, e));
        });
    }
    element_method(in, proto, "setCustomValidity", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> message = internals.to_utf8(js::argument(args, 0));
        if (!message)
            return std::nullopt;
        *message = dom::forms::normalized_newlines(*message);
        if (message->empty())
            internals.document->custom_validity.erase(&e);
        else
            internals.document->custom_validity[&e] = std::move(*message);
        internals.document->note_state_change();
        return js::Value::undefined();
    });
    if (labelable)
        install_labels(in, proto);
}

// --- Text control selection (HTML §4.10.18.6) ---------------------------------
// The selection is kept in code points of the value it was made in
// (dom::forms::TextSelection), by the host when it has one; the interface
// speaks UTF-16 code units of the API value.

std::size_t code_points_before(std::u32string_view value, std::size_t units)
{
    std::size_t at = 0;
    std::size_t index = 0;
    while (index < value.size()) {
        std::size_t const width = value[index] > 0xFFFF ? 2 : 1;
        if (at + width > units)
            break;
        at += width;
        ++index;
    }
    return index;
}

std::size_t units_before(std::u32string_view value, std::size_t points)
{
    std::size_t units = 0;
    for (std::size_t i = 0; i < points && i < value.size(); ++i)
        units += value[i] > 0xFFFF ? 2 : 1;
    return units;
}

std::optional<dom::forms::TextSelection> recorded_selection(Realm::Internals& in, dom::Element const& e)
{
    if (in.hooks.control_selection)
        return in.hooks.control_selection(e);
    if (auto const it = in.fallback_selections.find(&e); it != in.fallback_selections.end())
        return it->second;
    return std::nullopt;
}

void record_selection(Realm::Internals& in, dom::Element const& e, dom::forms::TextSelection const& selection)
{
    if (in.hooks.set_control_selection)
        in.hooks.set_control_selection(e, selection);
    else
        in.fallback_selections[&e] = selection;
}

// The selection in `value`; a control nothing has selected in has its caret
// at the start, as every engine has it.
dom::forms::TextSelection text_selection_of(Realm::Internals& in, dom::Element const& e, std::u32string_view value)
{
    return recorded_selection(in, e).value_or(dom::forms::TextSelection {}).clamped(value.size());
}

} // namespace

// After a control's value changed some way other than the value setter (a
// clean textarea's text, the value attribute, a type change): its selection
// held within the new value (§4.10.18.6). A type that takes no selection
// and becomes one that does puts the caret at the start.
void clamp_text_selection(Realm::Internals& in, dom::Element const& e, bool newly_selectable)
{
    if (!dom::forms::select_applies(e))
        return;
    if (newly_selectable) {
        record_selection(in, e, dom::forms::TextSelection {});
        return;
    }
    std::optional<dom::forms::TextSelection> const recorded = recorded_selection(in, e);
    if (!recorded)
        return;
    std::size_t const length = decode_utf8(control_value_of(in, e), true).size();
    dom::forms::TextSelection const held = recorded->clamped(length);
    if (!held.same_range(*recorded))
        record_selection(in, e, held);
}

// The same within a value of `length` code points the control's value went
// through on its way to the one it has now.
void clamp_text_selection_to(Realm::Internals& in, dom::Element const& e, std::size_t length)
{
    if (std::optional<dom::forms::TextSelection> const recorded = recorded_selection(in, e))
        record_selection(in, e, recorded->clamped(length));
}

namespace {

// selectionchange at a text control (§4.10.18.6 "schedule a selectionchange
// event"): one queued at a time, bubbling from the control.
void schedule_control_selectionchange(Realm::Internals& in, dom::Element const& e)
{
    if (!in.selectionchange_queued_at.insert(&e).second)
        return;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(in.wrap(const_cast<dom::Element&>(e))));
    in.post_task([&in, held, at = &e] {
        in.selectionchange_queued_at.erase(at);
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const task_roots(in.interpreter);
        EventObject* const event = in.new_event("Event", "selectionchange", true, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        in.dispatch(*event, held->value().as_object());
    });
}

// Records a new selection in `value` and, when it differs from the one
// there was, queues select at the control (bubbling, not cancelable) and a
// selectionchange.
void set_text_selection(Realm::Internals& in, dom::Element const& e, std::u32string_view value, dom::forms::TextSelection next,
    std::optional<dom::forms::TextSelection> before = std::nullopt)
{
    if (!before)
        before = text_selection_of(in, e, value);
    next = next.clamped(value.size());
    record_selection(in, e, next);
    if (before->same_range(next))
        return;
    const_cast<dom::Element&>(e).mark_style_self();
    in.realm.note_mutation();
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(in.wrap(const_cast<dom::Element&>(e))));
    in.post_task([&in, held] {
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const task_roots(in.interpreter);
        EventObject* const event = in.new_event("Event", "select", true, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        in.dispatch(*event, held->value().as_object());
    });
    schedule_control_selectionchange(in, e);
}

} // namespace

void Realm::text_control_selection_changed(dom::Element& control, bool selected)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    schedule_control_selectionchange(in, control);
    if (!selected)
        return;
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(in.wrap(control)));
    in.post_task([&in, held] {
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const task_roots(in.interpreter);
        EventObject* const event = in.new_event("Event", "select", true, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        in.dispatch(*event, held->value().as_object());
    });
}

// --- A reader's edits of a text control, for a host with no control state ----------

namespace {

// The inputs a reader types into: the text kinds, and a number.
bool typed_into(dom::Element const& element)
{
    if (element.is_html("textarea"))
        return true;
    if (!element.is_html("input"))
        return false;
    std::string const type = dom::forms::input_type(element);
    return type == "text" || type == "search" || type == "tel" || type == "url" || type == "email" || type == "password" || type == "number";
}

// The maxlength a reader's typing stops at, in UTF-16 code units.
std::optional<std::size_t> typing_limit(dom::Element const& control)
{
    dom::Attr const* const limit = control.find_attribute("maxlength");
    if (!limit)
        return std::nullopt;
    char* end = nullptr;
    long const value = std::strtol(limit->value.c_str(), &end, 10);
    if (end == limit->value.c_str() || value < 0)
        return std::nullopt;
    return static_cast<std::size_t>(value);
}

// The first edit since the value was committed: what it was is kept, for
// the change owed when the reader is done.
void note_typed(Realm::Internals& in, dom::Element const& control)
{
    if (in.typed_control == &control)
        return;
    in.realm.commit_text_control();
    in.typed_control = &control;
    in.typed_value_before = control_value_of(in, control);
}

}

std::optional<Realm::TextControl> Realm::text_control(dom::Element const& control)
{
    Internals& in = *m_internals;
    if (!typed_into(control))
        return std::nullopt;
    TextControl state;
    state.text = decode_utf8(control_value_of(in, control), true);
    state.selection = text_selection_of(in, control, state.text);
    return state;
}

bool Realm::edit_text_control(dom::Element& control, std::string_view input_type, std::size_t start, std::size_t end, std::u32string with)
{
    Internals& in = *m_internals;
    if (!typed_into(control) || dom::forms::actually_disabled(control) || control.has_attribute("readonly"))
        return false;
    std::u32string text = decode_utf8(control_value_of(in, control), true);
    start = std::min(start, text.size());
    end = std::clamp(end, start, text.size());
    if (!with.empty())
        with = std::u32string(ui::field_edit::within_max_length(text, start, end, with, typing_limit(control)));
    InputInit init;
    init.input_type = std::string(input_type);
    if (input_type.starts_with("insert") && input_type != "insertLineBreak" && input_type != "insertParagraph") {
        std::string data;
        for (char32_t const c : with)
            append_utf8(data, c);
        init.data = std::move(data);
    }
    // (The entry: a listener that takes this document's frame away ends the
    // realm only once the edit has returned.)
    Internals::HostEntry const host(in.agent);
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(control)));
    // beforeinput is told whether or not there is something to change, as
    // Chrome tells it; a page that cancels it has the edit as its own.
    if (!dispatch_input_event(control, "beforeinput", init) || in.ended || !control.is_connected()
        || (in.frame_element && !in.frame_element->is_connected()))
        return false;
    // The page may have moved the value under the edit: it is made to the
    // value as it stands, held within it.
    text = decode_utf8(control_value_of(in, control), true);
    start = std::min(start, text.size());
    end = std::clamp(end, start, text.size());
    if (start == end && with.empty())
        return false;
    note_typed(in, control);
    ui::field_edit::Edit const edit = ui::field_edit::replace(text, start, end, with);
    std::string value;
    for (char32_t const c : edit.text)
        append_utf8(value, c);
    set_control_value_of(in, control, std::move(value));
    dom::forms::TextSelection caret;
    caret.start = caret.end = edit.caret;
    record_selection(in, control, caret);
    control.mark_style_self();
    note_mutation();
    dispatch_input_event(control, "input", init);
    if (!in.ended)
        text_control_selection_changed(control, false);
    return true;
}

void Realm::select_in_text_control(dom::Element& control, dom::forms::TextSelection const& selection)
{
    Internals& in = *m_internals;
    if (!typed_into(control))
        return;
    std::u32string const text = decode_utf8(control_value_of(in, control), true);
    dom::forms::TextSelection const before = text_selection_of(in, control, text);
    dom::forms::TextSelection const next = selection.clamped(text.size());
    record_selection(in, control, next);
    if (before.same_range(next))
        return;
    control.mark_style_self();
    note_mutation();
    text_control_selection_changed(control, !next.collapsed() && !before.same_range(next));
}

void Realm::commit_text_control()
{
    Internals& in = *m_internals;
    dom::Element const* const control = std::exchange(in.typed_control, nullptr);
    std::string const before = std::move(in.typed_value_before);
    in.typed_value_before.clear();
    if (!control || !control->is_connected() || control_value_of(in, *control) == before)
        return;
    Internals* const owner = in.realm_of(control->document());
    (owner ? owner->realm : *this).dispatch_event(const_cast<dom::Element*>(control), "change", EventInit { true, false, false });
}

bool Realm::step_number_control(dom::Element& control, int steps)
{
    Internals& in = *m_internals;
    if (dom::forms::actually_disabled(control) || control.has_attribute("readonly"))
        return false;
    dom::forms::Stepped const stepped = dom::forms::stepped_value(control, control_value_of(in, control), steps);
    if (stepped.outcome != dom::forms::Stepped::Outcome::Moved)
        return false;
    InputInit init;
    init.input_type = "insertReplacementText";
    init.data = stepped.value;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(control)));
    if (!dispatch_input_event(control, "beforeinput", init) || in.ended || !control.is_connected()
        || (in.frame_element && !in.frame_element->is_connected()))
        return false;
    set_control_value_of(in, control, stepped.value);
    control.mark_style_self();
    note_mutation();
    dispatch_input_event(control, "input", init);
    if (!in.ended && control.is_connected())
        dispatch_event(&control, "change", EventInit { true, false, false });
    return true;
}

namespace {

dom::forms::TextSelection::Direction direction_named(std::string_view name)
{
    using Direction = dom::forms::TextSelection::Direction;
    return name == "backward" ? Direction::Backward : name == "forward" ? Direction::Forward : Direction::None;
}

std::string_view direction_name(dom::forms::TextSelection::Direction direction)
{
    using Direction = dom::forms::TextSelection::Direction;
    return direction == Direction::Backward ? "backward" : direction == Direction::Forward ? "forward" : "none";
}

// "Set the selection range" with start and end in code units (an end
// before the start is the start), and a direction by name.
void set_selection_range(Realm::Internals& in, dom::Element const& e, double start, double end, std::string_view direction,
    std::optional<dom::forms::TextSelection> before = std::nullopt)
{
    std::u32string const value = decode_utf8(control_value_of(in, e), true);
    std::size_t const length = units_before(value, value.size());
    std::size_t const t = std::min<std::size_t>(to_unsigned_long(end), length);
    std::size_t const s = std::min<std::size_t>(std::min<std::size_t>(to_unsigned_long(start), length), t);
    dom::forms::TextSelection next;
    next.start = code_points_before(value, s);
    next.end = code_points_before(value, t);
    next.direction = direction_named(direction);
    set_text_selection(in, e, value, next, before);
}

// An unsigned long argument (WebIDL: modulo 2^32), from a number the
// interpreter converts; nullopt when the conversion threw.
std::optional<double> unsigned_long_argument(Realm::Internals& in, js::Value const& value)
{
    std::optional<double> const number = in.interpreter.to_number(value);
    if (!number)
        return std::nullopt;
    return static_cast<double>(to_unsigned_long(*number));
}

void install_text_selection(Realm::Internals& in, js::Object& proto)
{
    using Selection = dom::forms::TextSelection;
    element_method(in, proto, "select", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        if (!dom::forms::select_applies(e))
            return js::Value::undefined();
        std::u32string const value = decode_utf8(control_value_of(internals, e), true);
        Selection all;
        all.start = 0;
        all.end = value.size();
        // A control whose selection does not show (email, number...) still
        // has its whole value taken, as the platform's own field would.
        set_text_selection(internals, e, value, all);
        // And it takes the focus, as in every engine: what is copied next
        // is its text.
        if (e.is_connected() && is_focusable(internals, e)) {
            FocusOptions quietly;
            quietly.prevent_scroll = true;
            move_focus(internals, &e, quietly);
        }
        return js::Value::undefined();
    });
    for (bool const is_start : { true, false }) {
        auto read = [is_start](Realm::Internals& internals, dom::Element& e) -> Native {
            if (!dom::forms::selection_applies(e))
                return js::Value::null();
            std::u32string const value = decode_utf8(control_value_of(internals, e), true);
            Selection const selection = text_selection_of(internals, e, value);
            return js::Value::number(static_cast<double>(units_before(value, is_start ? selection.start : selection.end)));
        };
        auto write = [is_start](Realm::Internals& internals, dom::Element& e, js::Value const& given) -> Native {
            // A null is 0 (WebIDL unsigned long?), anything else converted.
            std::optional<double> const number = given.is_null() ? std::optional<double>(0) : unsigned_long_argument(internals, given);
            if (!number)
                return std::nullopt;
            if (!dom::forms::selection_applies(e))
                return internals.throw_dom_exception("InvalidStateError", "The input element's type does not support selection.");
            std::u32string const value = decode_utf8(control_value_of(internals, e), true);
            Selection const selection = text_selection_of(internals, e, value);
            double const start = static_cast<double>(units_before(value, selection.start));
            double const end = static_cast<double>(units_before(value, selection.end));
            std::string_view const direction = direction_name(selection.direction);
            if (is_start)
                set_selection_range(internals, e, *number, std::max(end, *number), direction);
            else
                set_selection_range(internals, e, start, *number, direction);
            return js::Value::undefined();
        };
        element_accessor(in, proto, is_start ? "selectionStart" : "selectionEnd", read, write);
    }
    element_accessor(
        in, proto, "selectionDirection",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            if (!dom::forms::selection_applies(e))
                return js::Value::null();
            std::u32string const value = decode_utf8(control_value_of(internals, e), true);
            return internals.string(direction_name(text_selection_of(internals, e, value).direction));
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& given) -> Native {
            std::optional<std::string> const name = given.is_null() ? std::optional<std::string>("null") : string_of(internals, given);
            if (!name)
                return std::nullopt;
            if (!dom::forms::selection_applies(e))
                return internals.throw_dom_exception("InvalidStateError", "The input element's type does not support selection.");
            std::u32string const value = decode_utf8(control_value_of(internals, e), true);
            Selection const selection = text_selection_of(internals, e, value);
            set_selection_range(internals, e, static_cast<double>(units_before(value, selection.start)),
                static_cast<double>(units_before(value, selection.end)), *name);
            return js::Value::undefined();
        });
    element_method(in, proto, "setSelectionRange", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        if (args.size() < 2)
            return internals.interpreter.throw_type_error("setSelectionRange needs a start and an end");
        std::optional<double> const start = unsigned_long_argument(internals, args[0]);
        if (!start)
            return std::nullopt;
        std::optional<double> const end = unsigned_long_argument(internals, args[1]);
        if (!end)
            return std::nullopt;
        std::optional<std::string> direction = std::string("none");
        if (args.size() > 2 && !args[2].is_undefined()) {
            direction = string_of(internals, args[2]);
            if (!direction)
                return std::nullopt;
        }
        if (!dom::forms::selection_applies(e))
            return internals.throw_dom_exception("InvalidStateError", "The input element's type does not support selection.");
        set_selection_range(internals, e, *start, *end, *direction);
        return js::Value::undefined();
    });
    // setRangeText (§4.10.18.6): the text between two points (the
    // selection's, when none are given) replaced, and the selection put as
    // the mode says; the value is dirty after, and no input event is fired.
    element_method(in, proto, "setRangeText", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        if (args.empty())
            return internals.interpreter.throw_type_error("setRangeText needs the replacement");
        std::optional<std::string> const replacement_utf8 = string_of(internals, args[0]);
        if (!replacement_utf8)
            return std::nullopt;
        std::optional<double> start_arg;
        std::optional<double> end_arg;
        std::string mode = "preserve";
        if (args.size() > 1) {
            if (args.size() < 3)
                return internals.interpreter.throw_type_error("setRangeText needs both a start and an end");
            start_arg = unsigned_long_argument(internals, args[1]);
            if (!start_arg)
                return std::nullopt;
            end_arg = unsigned_long_argument(internals, args[2]);
            if (!end_arg)
                return std::nullopt;
            if (args.size() > 3 && !args[3].is_undefined()) {
                std::optional<std::string> const named = string_of(internals, args[3]);
                if (!named)
                    return std::nullopt;
                if (*named != "select" && *named != "start" && *named != "end" && *named != "preserve")
                    return internals.interpreter.throw_type_error("The provided value is not a valid SelectionMode");
                mode = *named;
            }
        }
        if (!dom::forms::selection_applies(e))
            return internals.throw_dom_exception("InvalidStateError", "The input element's type does not support selection.");
        std::u32string const value = decode_utf8(control_value_of(internals, e), true);
        Selection const selection = text_selection_of(internals, e, value);
        std::u16string text = js::utf16_from_utf8(to_utf8(value));
        std::size_t const length = text.size();
        std::size_t selection_start = units_before(value, selection.start);
        std::size_t selection_end = units_before(value, selection.end);
        std::size_t start = start_arg ? static_cast<std::size_t>(*start_arg) : selection_start;
        std::size_t end = end_arg ? static_cast<std::size_t>(*end_arg) : selection_end;
        if (start > end)
            return internals.throw_dom_exception("IndexSizeError", "The start is after the end.");
        start = std::min(start, length);
        end = std::min(end, length);
        std::u16string const replacement = js::utf16_from_utf8(*replacement_utf8);
        text.replace(start, end - start, replacement);
        std::size_t const new_end = start + replacement.size();
        if (mode == "select") {
            selection_start = start;
            selection_end = new_end;
        } else if (mode == "start") {
            selection_start = selection_end = start;
        } else if (mode == "end") {
            selection_start = selection_end = new_end;
        } else {
            std::ptrdiff_t const delta = static_cast<std::ptrdiff_t>(replacement.size()) - static_cast<std::ptrdiff_t>(end - start);
            if (selection_start > end)
                selection_start = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(selection_start) + delta);
            else if (selection_start > start)
                selection_start = start;
            if (selection_end > end)
                selection_end = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(selection_end) + delta);
            else if (selection_end > start)
                selection_end = new_end;
        }
        set_control_value_of(internals, e, js::utf8_from_utf16(text));
        set_selection_range(internals, e, static_cast<double>(selection_start), static_cast<double>(selection_end), "none", selection);
        return js::Value::undefined();
    });
}

void install_value_accessor(Realm::Internals& in, js::Object& proto)
{
    element_accessor(
        in, proto, "value",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            // A file input's value is in the filename mode (§4.10.5.4): the
            // first file's name behind C:\fakepath\, as every engine has it.
            if (e.is_html("input") && dom::forms::input_type(e) == "file") {
                auto const chosen = chosen_files_of(internals, e).first;
                return internals.string(chosen.empty() ? std::string() : "C:\\fakepath\\" + chosen.front().name);
            }
            return internals.string(control_value_of(internals, e));
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> text = value.is_nullish() ? std::optional<std::string>("") : string_of(internals, value);
            if (!text)
                return std::nullopt;
            if (e.is_html("input") && dom::forms::input_type(e) == "file") {
                // Only the empty string, which lets the files go.
                if (!text->empty())
                    return internals.throw_dom_exception("InvalidStateError", "A file input's value can only be set to the empty string.");
                set_chosen_files_of(internals, e, {});
                return js::Value::undefined();
            }
            set_control_value_of(internals, e, std::move(*text));
            return js::Value::undefined();
        });
}

// The option elements of a select (§4.10.7), in tree order.
std::vector<dom::Element*> options_of(dom::Element& select)
{
    std::vector<dom::Element*> options;
    for (dom::Element const* const option : dom::forms::select_options(select))
        options.push_back(const_cast<dom::Element*>(option));
    return options;
}

void collect_options(Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out)
{
    for (dom::Element* const option : options_of(static_cast<dom::Element&>(root)))
        out.push_back(option);
}

int selected_index_of(Realm::Internals& in, dom::Element& select)
{
    std::vector<dom::Element const*> const selected = selected_options_of(in, select);
    if (selected.empty())
        return -1;
    std::vector<dom::Element const*> const options = dom::forms::select_options(select);
    return static_cast<int>(std::find(options.begin(), options.end(), selected.front()) - options.begin());
}

Native set_selected_index(Realm::Internals& in, dom::Element& select, js::Value const& value)
{
    std::optional<double> const index = in.interpreter.to_number(value);
    if (!index)
        return std::nullopt;
    std::vector<dom::Element const*> const options = dom::forms::select_options(select);
    std::vector<dom::Element const*> chosen;
    double const at = std::isfinite(*index) ? std::trunc(*index) : 0;
    if (at >= 0 && at < static_cast<double>(options.size()))
        chosen.push_back(options[static_cast<std::size_t>(at)]);
    write_choice(in, select, chosen);
    return js::Value::undefined();
}

// A shorter length removes the last options, a longer one appends empty
// ones — up to 100,000 of them, as the specification caps it.
Native set_options_length(Realm::Internals& in, dom::Element& select, js::Value const& value)
{
    std::optional<double> const number = in.interpreter.to_number(value);
    if (!number)
        return std::nullopt;
    std::size_t const wanted = to_unsigned_long(*number);
    std::vector<dom::Element*> const options = options_of(select);
    if (wanted < options.size()) {
        for (std::size_t i = options.size(); i-- > wanted;)
            remove_node(in, *options[i]);
    } else if (wanted <= 100000) {
        for (std::size_t i = options.size(); i < wanted; ++i) {
            dom::Element* const option = select.document().create<dom::Element>(std::string(dom::ns::html), "option");
            if (!pre_insert(in, select, *option, nullptr))
                return std::nullopt;
        }
    }
    return js::Value::undefined();
}

// add(element, before) (§2.7.2.3): an option or a group of them, before
// another or before the option of a number, else at the end.
Native add_option(Realm::Internals& in, dom::Element& select, Args args)
{
    dom::Node* const added = in.realm.node_of(js::argument(args, 0));
    if (!added || !added->is_element()
        || !(static_cast<dom::Element*>(added)->is_html("option") || static_cast<dom::Element*>(added)->is_html("optgroup")))
        return in.interpreter.throw_type_error("parameter 1 is not of type 'HTMLOptionElement' or 'HTMLOptGroupElement'");
    js::Value const before = js::argument(args, 1);
    dom::Node* reference = in.realm.node_of(before);
    if (reference) {
        for (dom::Node const* at = &select; at; at = at->parent()) {
            if (at == added)
                return in.throw_dom_exception("HierarchyRequestError", "The element holds the select.");
        }
        bool inside = false;
        for (dom::Node const* at = reference->parent(); at && !inside; at = at->parent())
            inside = at == &select;
        if (!inside)
            return in.throw_dom_exception("NotFoundError", "The element to insert before is not in the select.");
        if (reference == added)
            return js::Value::undefined();
    } else if (!before.is_nullish()) {
        std::optional<double> const number = in.interpreter.to_number(before);
        if (!number)
            return std::nullopt;
        std::vector<dom::Element*> const options = options_of(select);
        double const at = std::isfinite(*number) ? std::trunc(*number) : 0;
        if (at >= 0 && at < static_cast<double>(options.size()))
            reference = options[static_cast<std::size_t>(at)];
    }
    dom::Node& parent = reference ? *reference->parent() : static_cast<dom::Node&>(select);
    if (!pre_insert(in, parent, *added, reference))
        return std::nullopt;
    return js::Value::undefined();
}

Native remove_option(Realm::Internals& in, dom::Element& select, js::Value const& which)
{
    std::optional<double> const index = in.interpreter.to_number(which);
    if (!index)
        return std::nullopt;
    std::vector<dom::Element*> const options = options_of(select);
    double const at = std::isfinite(*index) ? std::trunc(*index) : 0;
    if (at >= 0 && at < static_cast<double>(options.size()))
        remove_node(in, *options[static_cast<std::size_t>(at)]);
    return js::Value::undefined();
}

} // namespace

std::optional<bool> set_option_at(Realm::Internals& in, dom::Element& select, std::size_t index, js::Value const& value)
{
    std::vector<dom::Element*> const options = options_of(select);
    if (value.is_nullish()) {
        if (index < options.size())
            remove_node(in, *options[index]);
        return true;
    }
    dom::Node* const given = in.realm.node_of(value);
    if (!given || !given->is_element() || !static_cast<dom::Element&>(*given).is_html("option")) {
        in.interpreter.throw_type_error("The value is not of type 'HTMLOptionElement'");
        return std::nullopt;
    }
    if (index < options.size()) {
        dom::Element& there = *options[index];
        if (&there == given)
            return true;
        dom::Node& parent = *there.parent();
        if (!pre_insert(in, parent, *given, &there))
            return std::nullopt;
        remove_node(in, there);
        return true;
    }
    if (index > options.size() && index <= 100000 && !set_options_length(in, select, js::Value::number(static_cast<double>(index))))
        return std::nullopt;
    if (!pre_insert(in, select, *given, nullptr))
        return std::nullopt;
    return true;
}

namespace {

// A listed element (§4.10.2): what a form's and a fieldset's elements hold.
bool is_listed(dom::Element const& element)
{
    return element.is_html("input") || element.is_html("select") || element.is_html("textarea") || element.is_html("button")
        || element.is_html("fieldset") || element.is_html("output") || element.is_html("object")
        || element.document().form_associated_custom.contains(&element);
}

} // namespace

// The form controls of a form, in tree order (the listed elements).
std::vector<dom::Node*> form_controls(Realm::Internals& in, dom::Element& form)
{
    std::vector<dom::Node*> descendants;
    collect_descendants(form.root(), descendants);
    std::vector<dom::Node*> controls;
    for (dom::Node* node : descendants) {
        if (!node->is_element())
            continue;
        auto& element = static_cast<dom::Element&>(*node);
        if (is_listed(element) && form_owner_of(in, element) == &form)
            controls.push_back(node);
    }
    return controls;
}

namespace {

// A form's elements (§4.10.3): its controls without the image buttons.
void form_elements(Realm::Internals& in, dom::Node& form, std::vector<dom::Node*>& out)
{
    for (dom::Node* node : form_controls(in, static_cast<dom::Element&>(form))) {
        auto const& element = static_cast<dom::Element const&>(*node);
        if (!(element.is_html("input") && dom::forms::input_type(element) == "image"))
            out.push_back(node);
    }
}

// --- Constraint validation (§4.10.20) ----------------------------------------------------

// A form's: every control of it checked, an invalid event at each that is
// not valid (§4.10.20.2 "statically validate the constraints").
bool check_form(Realm::Internals& in, dom::Element& form)
{
    bool valid = true;
    for (dom::Node* node : form_controls(in, form)) {
        if (!check_one(in, static_cast<dom::Element&>(*node)))
            valid = false;
    }
    return valid;
}

} // namespace

// The script's half of a form's submission (§4.10.21.3 steps 6.4–6.7):
// unless the form or its submitter says novalidate, its constraints are
// checked interactively and an invalid form is not submitted; then the
// submit event (a SubmitEvent naming the submitter), which a listener may
// cancel. True when the host should go on and submit.
bool request_submission(Realm::Internals& in, dom::Element& form, dom::Element* submitter)
{
    // The form's "firing submission events" flag (§4.10.21.3 step 6.1): a
    // submission asked for while its invalid or submit events are being
    // fired does nothing.
    static thread_local std::vector<dom::Element const*> firing;
    if (std::find(firing.begin(), firing.end(), &form) != firing.end())
        return false;
    firing.push_back(&form);
    struct Lowered {
        dom::Element const* form;
        ~Lowered() { std::erase(firing, form); }
    } const lowered { &form };
    bool const no_validate = form.has_attribute("novalidate") || (submitter && submitter->has_attribute("formnovalidate"));
    if (!no_validate && !check_form(in, form)) {
        for (dom::Node* node : form_controls(in, form)) {
            auto& control = static_cast<dom::Element&>(*node);
            if (will_validate(control) && !dom::forms::validity_state(control).valid()) {
                in.console("warn", "The form was not submitted: " + dom::forms::validation_message(control));
                break;
            }
        }
        return false;
    }
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* event = in.new_event("SubmitEvent", "submit", true, true);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->related_target = submitter ? js::Value::object(in.wrap(*submitter)) : js::Value::null();
    return in.dispatch(*event, in.wrap(form));
}

namespace {

void install_validity(Realm::Internals& in)
{
    js::Object* validity = define_interface(in, "ValidityState", nullptr);
    struct Flag {
        char const* name;
        bool dom::forms::Validity::*member;
    };
    static constexpr Flag flags[] = { { "valueMissing", &dom::forms::Validity::value_missing }, { "typeMismatch", &dom::forms::Validity::type_mismatch },
        { "patternMismatch", &dom::forms::Validity::pattern_mismatch }, { "tooLong", &dom::forms::Validity::too_long },
        { "tooShort", &dom::forms::Validity::too_short }, { "rangeUnderflow", &dom::forms::Validity::range_underflow },
        { "rangeOverflow", &dom::forms::Validity::range_overflow }, { "stepMismatch", &dom::forms::Validity::step_mismatch },
        { "badInput", &dom::forms::Validity::bad_input }, { "customError", &dom::forms::Validity::custom_error } };
    for (Flag const& flag : flags) {
        bool dom::forms::Validity::* const member = flag.member;
        define_getter(in, *validity, flag.name, [member](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            auto* self = this_value.is_object() ? dynamic_cast<ValidityStateObject*>(this_value.as_object()) : nullptr;
            if (!self)
                return interp.throw_type_error("Illegal invocation");
            dom::Element const* const element = self->element();
            return js::Value::boolean(element ? dom::forms::validity_state(*element).*member : false);
        });
    }
    define_getter(in, *validity, "valid", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* self = this_value.is_object() ? dynamic_cast<ValidityStateObject*>(this_value.as_object()) : nullptr;
        if (!self)
            return interp.throw_type_error("Illegal invocation");
        dom::Element const* const element = self->element();
        return js::Value::boolean(!element || dom::forms::validity_state(*element).valid());
    });
}

} // namespace

bool will_validate_element(dom::Element const& element)
{
    return will_validate(element);
}

bool check_validity_of(Realm::Internals& in, dom::Element& element)
{
    return check_one(in, element);
}

js::Value labels_of(Realm::Internals& in, dom::Element& element)
{
    return labels_for(in, element);
}

static js::Value form_collection(Realm::Internals& in, dom::Element& form)
{
    return same_live_collection(in, form, "elements", "HTMLFormControlsCollection", form_elements, true, Naming::Controls);
}

// The images a form owns, which answer to a name no control has.
static js::Value form_images(Realm::Internals& in, dom::Element& form)
{
    return same_live_collection(
        in, form, "images", "NodeList",
        [](Realm::Internals&, dom::Node& from, std::vector<dom::Node*>& out) {
            std::vector<dom::Node*> nodes;
            collect_descendants(from.root(), nodes);
            for (dom::Node* node : nodes) {
                if (node->is_element() && static_cast<dom::Element*>(node)->is_html("img")
                    && dom::forms::form_owner(static_cast<dom::Element&>(*node)) == &from)
                    out.push_back(node);
            }
        },
        true, Naming::Controls);
}

std::vector<dom::Node*> const& form_members(Realm::Internals& in, dom::Element& form)
{
    return live_members(form_collection(in, form));
}

std::vector<std::string> form_names(Realm::Internals& in, dom::Element& form)
{
    std::vector<std::string> names = live_names(form_collection(in, form));
    auto const add = [&names](std::string const& name) {
        if (std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(name);
    };
    for (std::string const& name : live_names(form_images(in, form)))
        add(name);
    if (auto const past = form.document().past_form_names.find(&form); past != form.document().past_form_names.end()) {
        for (auto const& [name, element] : past->second) {
            if (dom::forms::form_owner(*element) == &form)
                add(name);
        }
    }
    return names;
}

js::Value form_named_item(Realm::Internals& in, dom::Element& form, std::string_view name)
{
    if (name.empty())
        return js::Value::undefined();
    std::optional<js::Value> found = collection_named_item(form_collection(in, form), name);
    if (!found || found->is_null())
        found = collection_named_item(form_images(in, form), name);
    // The past names map: an element once reached by a name goes by it as
    // long as it is the form's, whatever it is called since.
    auto& past = form.document().past_form_names;
    if (found && !found->is_null()) {
        dom::Node* const node = in.realm.node_of(*found);
        if (node != nullptr && node->is_element()) {
            auto& names = past[&form];
            auto const known = std::find_if(names.begin(), names.end(), [name](auto const& entry) { return entry.first == name; });
            if (known == names.end())
                names.emplace_back(std::string(name), static_cast<dom::Element*>(node));
            else
                known->second = static_cast<dom::Element*>(node);
        }
        return *found;
    }
    if (auto const names = past.find(&form); names != past.end()) {
        std::erase_if(names->second, [&form](auto const& entry) { return dom::forms::form_owner(*entry.second) != &form; });
        for (auto const& [known, element] : names->second) {
            if (known == name)
                return js::Value::object(in.wrap(*element));
        }
    }
    return js::Value::undefined();
}

js::Object* new_validity_state(Realm::Internals& in, NodeWrapper& wrapper)
{
    return in.interpreter.heap().allocate<ValidityStateObject>(in.prototype("ValidityState"), &wrapper);
}

namespace {

// Whether one node is out of another's sight inside a shadow tree: its
// tree is a shadow tree the other is not inside. An offsetParent is never
// such a node, whatever the root's mode — a script holding an element is
// not handed the inside of a component it was slotted into (every engine;
// WPT shadow-dom/offsetTop-offsetLeft-across-shadow-boundaries).
bool shadow_hidden(dom::Node const& node, dom::Node const& from)
{
    dom::Node const& root = node.root();
    if (!root.is_shadow_root())
        return false;
    for (dom::Node const* at = &from; at != nullptr;) {
        if (at == &root)
            return false;
        dom::Node const* const parent = at->parent();
        at = parent != nullptr || !at->is_shadow_root() ? parent : &static_cast<dom::ShadowRoot const&>(*at).host();
    }
    return true;
}

// An element's offsetParent (CSSOM View §7): none for one without a box,
// the root, the body and a fixed box; otherwise the nearest ancestor in the
// flat tree that holds absolutely positioned boxes, is the body, or is a
// table or a cell around a box that is not positioned. An ancestor inside
// a shadow tree the element is not in is never the answer, and a fixed one
// there ends the search with none. Every body element has none.
dom::Element* offset_parent_of(Realm::Internals& in, dom::Element& element)
{
    dom::Element* const body = body_element(*in.document);
    bool const root = element.parent() != nullptr && element.parent()->type() == dom::NodeType::Document;
    if (root || element.is_html("body"))
        return nullptr;
    if (!in.hooks.computed_style)
        return body;
    css::ComputedStyle const* const own = in.hooks.computed_style(element);
    if (own == nullptr || own->display == css::Display::Contents || own->position == css::Position::Fixed)
        return nullptr;
    // Nothing in a display: none subtree has a box, and nothing outside the
    // flat tree (a host's child no slot takes).
    for (dom::Node const* at = &element; at != nullptr && at->type() != dom::NodeType::Document; at = dom::flat_parent(*at)) {
        if (!at->is_element())
            return nullptr;
        css::ComputedStyle const* const style = in.hooks.computed_style(static_cast<dom::Element const&>(*at));
        if (style == nullptr || style->display == css::Display::None)
            return nullptr;
        if (dom::flat_parent(*at) == nullptr)
            return nullptr;
    }
    for (dom::Node* at = dom::flat_parent(element); at != nullptr && at->is_element(); at = dom::flat_parent(*at)) {
        auto& ancestor = static_cast<dom::Element&>(*at);
        css::ComputedStyle const* const style = in.hooks.computed_style(ancestor);
        if (shadow_hidden(ancestor, element)) {
            if (style != nullptr && style->position == css::Position::Fixed)
                return nullptr;
            continue;
        }
        if ((style != nullptr && style->contains_absolute()) || &ancestor == body)
            return &ancestor;
        if (!own->positioned() && (ancestor.is_html("td") || ancestor.is_html("th") || ancestor.is_html("table")))
            return &ancestor;
    }
    return nullptr;
}

// A control's checkedness set: a radio button checked unchecks the rest of
// its group (§4.10.5.1.15).
void set_checkedness(Realm::Internals& in, dom::Element& element, bool checked)
{
    if (checked && element.is_html("input") && dom::forms::input_type(element) == "radio") {
        dom::forms::each_in_radio_group(element, [&](dom::Element const& other) {
            if (&other != &element && control_checked_of(in, other))
                set_control_checked_of(in, other, false);
        });
    }
    set_control_checked_of(in, element, checked);
}

// A form reset (§4.10.21.5): the reset event, which a listener may cancel,
// then every control put back as its markup has it.
void reset_form(Realm::Internals& in, dom::Element& form)
{
    if (!in.realm.dispatch_event(&form, "reset", Realm::EventInit { true, true, false }))
        return;
    for (dom::Node* control : form_controls(in, form)) {
        auto& element = static_cast<dom::Element&>(*control);
        if (element.document().form_associated_custom.contains(&element)) {
            form_associated_reset(in, element);
            continue;
        }
        if (element.is_html("output")) {
            auto kept = element.document().output_defaults.extract(&element);
            if (!kept.empty())
                replace_children_with_text(in, element, kept.mapped());
            continue;
        }
        if (element.is_html("select")) {
            // As the markup has it, whatever was chosen since.
            for (dom::Element const* const option : dom::forms::select_options(element)) {
                if (dirty_checked_of(in, *option))
                    forget_checked(in, *option);
            }
            forget_checked(in, element);
            continue;
        }
        if (element.is_html("input") && dom::forms::input_type(element) == "file")
            set_chosen_files_of(in, element, {});
        write_dirty_value(in, element, std::nullopt);
        if (element.is_html("input"))
            forget_checked(in, element);
        element.mark_style_self();
        in.realm.note_mutation();
    }
}

enum class Activation : std::uint8_t { None, Checkbox, Radio, Submit, Reset, Hyperlink, Label, Summary, Picker, PopoverTarget };

// What a click sets off at an element (the activation behaviours of HTML's
// elements): a disabled control's nothing.
Activation activation_of(dom::Element const& element)
{
    if ((element.is_html("a") || element.is_html("area")) && element.has_attribute("href"))
        return Activation::Hyperlink;
    if (element.is_html("input")) {
        if (dom::forms::actually_disabled(element))
            return Activation::None;
        std::string const type = dom::forms::input_type(element);
        if (type == "checkbox")
            return Activation::Checkbox;
        if (type == "radio")
            return Activation::Radio;
        if (type == "submit" || type == "image")
            return Activation::Submit;
        if (type == "reset")
            return Activation::Reset;
        if (type == "file" || type == "color")
            return Activation::Picker;
        if (type == "button" && element.has_attribute("popovertarget"))
            return Activation::PopoverTarget;
        return Activation::None;
    }
    if (element.is_html("button")) {
        if (dom::forms::actually_disabled(element))
            return Activation::None;
        // An unknown type is a submit button's (§4.10.6); in that auto state
        // one that names a command submits nothing.
        std::string const type = dom::forms::attribute_lower(element, "type");
        if (type == "reset")
            return Activation::Reset;
        if (type == "button")
            return element.has_attribute("popovertarget") ? Activation::PopoverTarget : Activation::None;
        if (type != "submit" && (element.has_attribute("commandfor") || element.has_attribute("command")))
            return Activation::None;
        return Activation::Submit;
    }
    if (element.is_html("label"))
        return Activation::Label;
    if (element.is_html("summary")) {
        // The details' summary: its first summary child (§4.11.1).
        dom::Node const* const parent = element.parent();
        if (parent != nullptr && parent->is_element() && static_cast<dom::Element const&>(*parent).is_html("details")) {
            for (dom::Node const* child : parent->children()) {
                if (child->is_element() && static_cast<dom::Element const&>(*child).is_html("summary"))
                    return child == &element ? Activation::Summary : Activation::None;
            }
        }
    }
    return Activation::None;
}

// Interactive content (§3.2.5.2.7), at which a click inside a label is the
// content's own and not the label's.
bool interactive_content(dom::Element const& element)
{
    if (!element.is_html())
        return false;
    if (element.is_html("a"))
        return element.has_attribute("href");
    if (element.is_html("audio") || element.is_html("video"))
        return element.has_attribute("controls");
    if (element.is_html("img"))
        return element.has_attribute("usemap");
    if (element.is_html("input"))
        return dom::forms::input_type(element) != "hidden";
    return element.is_html("button") || element.is_html("details") || element.is_html("embed") || element.is_html("iframe")
        || element.is_html("label") || element.is_html("select") || element.is_html("textarea");
}

// The elements whose click is being dispatched with its activation now:
// a label's click on its control must not come back to the label.
std::vector<dom::Element const*>& clicks_in_progress()
{
    static thread_local std::vector<dom::Element const*> elements;
    return elements;
}

} // namespace

// --- Popovers (HTML §6.12) ---------------------------------------------------------------

namespace {

enum class PopoverKind : std::uint8_t { None, Auto, Manual, Hint };

// The popover attribute's state: auto when empty or "auto", manual and hint
// by name, manual for any other value; none without the attribute.
PopoverKind popover_kind(dom::Element const& element)
{
    dom::Attr const* const attribute = element.find_attribute("popover");
    if (attribute == nullptr)
        return PopoverKind::None;
    std::string const value = dom::forms::attribute_lower(element, "popover");
    if (value.empty() || value == "auto")
        return PopoverKind::Auto;
    if (value == "hint")
        return PopoverKind::Hint;
    return PopoverKind::Manual;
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
    if (!expected_open && element.is_html("dialog") && element.has_attribute("open"))
        return { false, std::pair<std::string_view, std::string_view> { "InvalidStateError", "The popover is an open dialog." } };
    return { true, std::nullopt };
}

// beforetoggle at the popover (a ToggleEvent, cancelable on the way open);
// true unless a listener canceled the opening.
bool fire_beforetoggle(Realm::Internals& in, dom::Element& element, bool opening)
{
    Realm::Internals::Entry const entry(in);
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* event = in.new_event("ToggleEvent", "beforetoggle", false, opening);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->old_state = opening ? "closed" : "open";
    event->new_state = opening ? "open" : "closed";
    in.dispatch(*event, in.wrap(element));
    return !opening || !event->default_prevented;
}

// The document's open popovers of a kind, in tree order (the shadow trees
// included), each as it stands now.
std::vector<dom::Element*> open_popovers(dom::Document& document, PopoverKind kind)
{
    std::vector<dom::Element*> found;
    std::vector<dom::Node*> pending { &document };
    while (!pending.empty()) {
        dom::Node* const current = pending.back();
        pending.pop_back();
        if (current->is_element()) {
            auto& element = static_cast<dom::Element&>(*current);
            if (element.popover_open() && popover_kind(element) == kind)
                found.push_back(&element);
            if (dom::ShadowRoot* const shadow = element.shadow_root())
                pending.push_back(shadow);
        }
        auto const& children = current->children();
        for (auto it = children.rbegin(); it != children.rend(); ++it)
            pending.push_back(*it);
    }
    return found;
}

bool shadow_including_inclusive_ancestor(dom::Node const& ancestor, dom::Node const* node)
{
    for (; node != nullptr; node = node->parent_or_host()) {
        if (node == &ancestor)
            return true;
    }
    return false;
}

// "Hide popover": beforetoggle (unless told not to fire events), closed,
// and the toggle event queued.
void hide_popover(Realm::Internals& in, dom::Element& element, bool fire_events)
{
    if (!element.popover_open())
        return;
    if (fire_events) {
        fire_beforetoggle(in, element, false);
        // A listener may have closed it, or taken it away, meanwhile.
        if (!element.popover_open())
            return;
    }
    element.set_popover_open(false);
    if (fire_events)
        queue_toggle_event(in, element, true, false);
}

// "Show popover". Opening an auto popover (or a hint) closes the others of
// its kind that are not its ancestors — the stack its light dismiss keeps,
// here kept as the open popovers' tree; an auto popover closes the hints.
Native show_popover(Realm::Internals& in, dom::Element& element, bool throw_exceptions)
{
    PopoverCheck const check = check_popover_validity(element, false);
    if (!check.valid) {
        if (check.error && throw_exceptions)
            return in.throw_dom_exception(check.error->first, check.error->second);
        return js::Value::undefined();
    }
    if (!fire_beforetoggle(in, element, true))
        return js::Value::undefined();
    // The listeners may have changed everything.
    PopoverCheck const again = check_popover_validity(element, false);
    if (!again.valid) {
        if (again.error && throw_exceptions)
            return in.throw_dom_exception(again.error->first, again.error->second);
        return js::Value::undefined();
    }
    PopoverKind const kind = popover_kind(element);
    if (kind == PopoverKind::Auto || kind == PopoverKind::Hint) {
        std::vector<dom::Element*> others = open_popovers(element.document(), PopoverKind::Hint);
        if (kind == PopoverKind::Auto) {
            std::vector<dom::Element*> const autos = open_popovers(element.document(), PopoverKind::Auto);
            others.insert(others.end(), autos.begin(), autos.end());
        }
        js::Interpreter::Roots const roots(in.interpreter);
        for (dom::Element* other : others)
            in.interpreter.root(js::Value::object(in.wrap(*other)));
        // Innermost first, as the stack is unwound.
        for (auto it = others.rbegin(); it != others.rend(); ++it) {
            if (*it != &element && !shadow_including_inclusive_ancestor(**it, &element))
                hide_popover(in, **it, true);
        }
        if (popover_kind(element) == PopoverKind::None || element.popover_open() || !element.is_connected())
            return js::Value::undefined();
    }
    element.set_popover_open(true);
    queue_toggle_event(in, element, false, true);
    return js::Value::undefined();
}

Native hide_popover_checked(Realm::Internals& in, dom::Element& element, bool throw_exceptions)
{
    PopoverCheck const check = check_popover_validity(element, true);
    if (!check.valid) {
        if (check.error && throw_exceptions)
            return in.throw_dom_exception(check.error->first, check.error->second);
        return js::Value::undefined();
    }
    // An auto popover's descendants in the stack go with it.
    if (popover_kind(element) == PopoverKind::Auto) {
        std::vector<dom::Element*> const autos = open_popovers(element.document(), PopoverKind::Auto);
        js::Interpreter::Roots const roots(in.interpreter);
        for (dom::Element* other : autos)
            in.interpreter.root(js::Value::object(in.wrap(*other)));
        for (auto it = autos.rbegin(); it != autos.rend(); ++it) {
            if (*it != &element && shadow_including_inclusive_ancestor(element, *it))
                hide_popover(in, **it, true);
        }
    }
    hide_popover(in, element, true);
    return js::Value::undefined();
}

// A popover target button's activation (§6.12.3): its popovertarget's
// element in the same tree, shown, hidden or toggled as popovertargetaction
// says — nothing for a click from inside that popover.
void run_popover_target(Realm::Internals& in, dom::Element& button, dom::Node const& event_target)
{
    dom::Attr const* const target_id = button.find_attribute("popovertarget");
    if (target_id == nullptr || dom::forms::actually_disabled(button))
        return;
    dom::Element* const popover = element_by_id(button.root(), target_id->value);
    if (popover == nullptr || popover_kind(*popover) == PopoverKind::None)
        return;
    if (shadow_including_inclusive_ancestor(*popover, &event_target)
        && shadow_including_inclusive_ancestor(button, popover))
        return;
    std::string const action = dom::forms::attribute_lower(button, "popovertargetaction");
    bool const open = popover->popover_open();
    if (open && (action == "hide" || (action != "show" && action != "hide")))
        (void)hide_popover_checked(in, *popover, false);
    else if (!open && (action == "show" || (action != "show" && action != "hide")))
        (void)show_popover(in, *popover, false);
    if (in.interpreter.has_exception())
        in.interpreter.clear_exception();
}

} // namespace

void popover_attribute_written(Realm::Internals& in, dom::Element& element, std::optional<std::string> const& old_value)
{
    if (!element.popover_open())
        return;
    // The kind it was shown as is the one it stays: a change hides it.
    dom::Attr const* const now = element.find_attribute("popover");
    if (now != nullptr && old_value && ascii_lower(*old_value) == ascii_lower(now->value))
        return;
    hide_popover(in, element, true);
}

void popovers_removed(dom::Node& subtree)
{
    std::vector<dom::Node*> pending { &subtree };
    while (!pending.empty()) {
        dom::Node* const current = pending.back();
        pending.pop_back();
        if (current->is_element()) {
            auto& element = static_cast<dom::Element&>(*current);
            element.set_popover_open(false);
            if (dom::ShadowRoot* const shadow = element.shadow_root())
                pending.push_back(shadow);
        }
        for (dom::Node* const child : current->children())
            pending.push_back(child);
    }
}

bool dispatch_with_activation(Realm::Internals& in, dom::Element& target, bool bubbles, std::function<bool()> const& dispatch)
{
    // DOM §2.9 steps 5 and 11: the activation target is the target when it
    // has a behaviour, else, for a click that bubbles, its nearest ancestor
    // that has one.
    dom::Element* subject = nullptr;
    dom::Element* passive = nullptr;
    Activation kind = Activation::None;
    for (dom::Node* node = &target; node != nullptr; node = bubbles ? node->parent_or_host() : nullptr) {
        if (!node->is_element())
            continue;
        auto& element = static_cast<dom::Element&>(*node);
        if (Activation const found = activation_of(element); found != Activation::None) {
            subject = &element;
            kind = found;
            break;
        }
        // An input that does nothing now may by the time its listeners ran.
        if (passive == nullptr && element.is_html("input"))
            passive = &element;
    }
    if (subject == nullptr && passive == nullptr)
        return dispatch();
    if (subject == nullptr) {
        subject = passive;
        passive = nullptr;
    }
    // The legacy-pre-activation behaviour: a checkbox or radio button shows
    // its new state to the click's listeners.
    bool const was_checked = (kind == Activation::Checkbox || kind == Activation::Radio) && control_checked_of(in, *subject);
    dom::Element* previous_radio = nullptr;
    bool was_indeterminate = false;
    if (kind == Activation::Checkbox) {
        was_indeterminate = subject->document().indeterminate.erase(subject) != 0;
        set_checkedness(in, *subject, !was_checked);
    } else if (kind == Activation::Radio) {
        dom::forms::each_in_radio_group(*subject, [&](dom::Element const& other) {
            if (previous_radio == nullptr && control_checked_of(in, other))
                previous_radio = const_cast<dom::Element*>(&other);
        });
        set_checkedness(in, *subject, true);
    }
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(*subject)));
    bool const proceed = dispatch();
    if (!proceed) {
        // The legacy-canceled-activation behaviour: put back — the element
        // as it was, whatever type a listener gave it since, and the radio
        // button that was checked before it.
        if (kind == Activation::Checkbox) {
            if (was_indeterminate)
                subject->document().indeterminate.insert(subject);
            else
                subject->document().indeterminate.erase(subject);
            set_control_checked_of(in, *subject, was_checked);
        } else if (kind == Activation::Radio) {
            set_control_checked_of(in, *subject, was_checked);
            if (previous_radio != nullptr && previous_radio != subject)
                set_checkedness(in, *previous_radio, true);
        }
        return false;
    }
    // What a control does is up to the type its listeners left it, and
    // nothing when they disabled it.
    if (passive != nullptr) {
        if (Activation const now = activation_of(*passive); now != Activation::None && now != Activation::Checkbox && now != Activation::Radio) {
            subject = passive;
            kind = now;
        }
    } else if (subject->is_html("input") || subject->is_html("button")) {
        Activation const now = activation_of(*subject);
        // (A box or a radio button disabled meanwhile still says it changed.)
        bool const still = (kind == Activation::Checkbox || kind == Activation::Radio)
            && dom::forms::input_type(*subject) == (kind == Activation::Checkbox ? "checkbox" : "radio");
        if (now != kind && !still)
            kind = now == Activation::Checkbox || now == Activation::Radio ? Activation::None : now;
    }
    switch (kind) {
    case Activation::Checkbox:
    case Activation::Radio:
        // §4.10.5.1.15/16: input, then change, when the state moved.
        if (subject->is_connected() && (kind == Activation::Checkbox || !was_checked)) {
            in.realm.dispatch_event(subject, "input", Realm::EventInit { true, false, true });
            in.realm.dispatch_event(subject, "change", Realm::EventInit { true, false, false });
        }
        break;
    case Activation::Submit:
        if (dom::Element* const form = form_owner_of(in, *subject); form != nullptr && subject->is_connected()) {
            submit_form(in, *form, subject, false);
        } else if (form == nullptr) {
            // A submit button with no form to submit targets its popover.
            run_popover_target(in, *subject, target);
        }
        break;
    case Activation::PopoverTarget:
        run_popover_target(in, *subject, target);
        break;
    case Activation::Reset:
        if (dom::Element* const form = form_owner_of(in, *subject); form != nullptr && subject->is_connected())
            reset_form(in, *form);
        break;
    case Activation::Picker:
        // §4.10.5.1.18: the chooser, when the page has the reader's
        // activation (a script's click() in a click handler, the usual way a
        // styled button opens it); its answer comes as input and change.
        if (subject->is_connected() && in.hooks.show_picker && (!in.hooks.user_activation || in.hooks.user_activation()))
            in.hooks.show_picker(*subject);
        break;
    case Activation::Hyperlink: {
        dom::Attr const* const href = subject->find_attribute("href");
        std::optional<net::Url> const url = href ? net::parse_url(href->value, &in.base_url()) : std::nullopt;
        if (!url || !subject->is_connected())
            break;
        std::string const rel = dom::forms::attribute_lower(*subject, "rel");
        follow_hyperlink(in, *url, target_of(*subject), rel.find("noreferrer") != std::string::npos);
        break;
    }
    case Activation::Label: {
        // §4.10.4: the control clicked, unless the click was at it, or at
        // interactive content inside the label — a nearer activation
        // target, which would have been chosen instead.
        dom::Element* const control = labeled_control(in, *subject);
        auto& in_progress = clicks_in_progress();
        if (control == nullptr || control == &target || std::find(in_progress.begin(), in_progress.end(), control) != in_progress.end())
            break;
        bool at_content = false;
        for (dom::Node* node = &target; node != nullptr && node != subject && !at_content; node = node->parent_or_host())
            at_content = node->is_element() && interactive_content(static_cast<dom::Element&>(*node));
        if (at_content)
            break;
        if (control->has_attribute("disabled"))
            break;
        in_progress.push_back(control);
        Realm::MouseInit init;
        dispatch_with_activation(in, *control, true, [&] { return in.realm.dispatch_mouse_event(*control, "click", init); });
        in_progress.pop_back();
        break;
    }
    case Activation::Summary: {
        auto& details = static_cast<dom::Element&>(*subject->parent());
        if (details.has_attribute("open"))
            remove_attribute(in, details, "open");
        else
            set_attribute(in, details, "open", "");
        break;
    }
    case Activation::None:
        break;
    }
    return true;
}

bool Realm::activate_summary_at(dom::Element& target)
{
    Internals& in = *m_internals;
    for (dom::Node* node = &target; node != nullptr; node = node->parent_or_host()) {
        if (!node->is_element())
            continue;
        auto& element = static_cast<dom::Element&>(*node);
        Activation const kind = activation_of(element);
        if (kind == Activation::None)
            continue;
        if (kind != Activation::Summary)
            return false;
        auto& details = static_cast<dom::Element&>(*element.parent());
        if (details.has_attribute("open"))
            remove_attribute(in, details, "open");
        else
            set_attribute(in, details, "open", "");
        return true;
    }
    return false;
}

bool Realm::keyboard_click(dom::Element& element, KeyInit const& keys)
{
    // A click from the keyboard (HTML §6.4 "fire a synthetic pointer event"
    // named click with not trusted flag unset, as both engines send it): no
    // pointer or mouse event before it, detail 0, no coordinates, the keys'
    // modifiers; then the element's activation behavior unless canceled.
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    MouseInit init;
    init.ctrl = keys.ctrl;
    init.shift = keys.shift;
    init.alt = keys.alt;
    init.meta = keys.meta;
    init.detail = 0;
    return dispatch_with_activation(in, element, true, [&] { return dispatch_mouse_event(element, "click", init); });
}

bool keyboard_activates(dom::Element const& element, std::string_view key)
{
    // Enter follows a link and presses a button (on keydown); Space presses
    // a button, a check box or a radio button (on keyup); either toggles a
    // details' summary — as both engines do it.
    bool const enter = key == "Enter";
    bool const space = key == " ";
    if (!enter && !space)
        return false;
    if (element.is_html("a") || element.is_html("area"))
        return enter && element.has_attribute("href");
    if (element.is_html("button"))
        return !dom::forms::actually_disabled(element);
    if (element.is_html("input")) {
        if (dom::forms::actually_disabled(element))
            return false;
        std::string const type = dom::forms::input_type(element);
        if (type == "submit" || type == "reset" || type == "button" || type == "image" || type == "file")
            return true;
        return space && (type == "checkbox" || type == "radio");
    }
    if (element.is_html("summary"))
        return activation_of(element) == Activation::Summary;
    return false;
}

void close_dialog(Realm::Internals& in, dom::Element& dialog, std::optional<std::string> const& result)
{
    // HTML §4.11.4 "close the dialog": its close event comes in a task.
    if (!dialog.has_attribute("open"))
        return;
    remove_attribute(in, dialog, "open");
    if (result)
        in.dialog_results[&dialog] = *result;
    in.post_task([&in, &dialog] { in.realm.dispatch_event(&dialog, "close", Realm::EventInit { false, false, false }); });
}

void Realm::submit_form(dom::Element& form, dom::Element* submitter)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    bindings::submit_form(in, form, submitter, false);
}

bool Realm::implicit_submission(dom::Element& field)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    dom::Element* const form = form_owner_of(in, field);
    if (!form)
        return false;
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(*form)));
    // The default button: the form's first submit button in tree order.
    int blocking = 0;
    for (dom::Node* const node : form_controls(in, *form)) {
        if (!node->is_element())
            continue;
        auto& control = static_cast<dom::Element&>(*node);
        std::string const type = dom::forms::attribute_lower(control, "type");
        bool const submit_button = (control.is_html("button") && (type.empty() || type == "submit" || (type != "reset" && type != "button")))
            || (control.is_html("input") && (type == "submit" || type == "image"));
        if (submit_button) {
            if (!dom::forms::actually_disabled(control))
                keyboard_click(control, KeyInit {});
            return true;
        }
        // The fields that block implicit submission: the inputs a reader
        // types a value into.
        if (control.is_html("input")) {
            std::string const kind = dom::forms::input_type(control);
            if (kind == "text" || kind == "search" || kind == "tel" || kind == "url" || kind == "email" || kind == "password"
                || kind == "date" || kind == "month" || kind == "week" || kind == "time" || kind == "datetime-local" || kind == "number")
                ++blocking;
        }
    }
    if (blocking > 1)
        return true;
    bindings::submit_form(in, *form, nullptr, false);
    return true;
}

// --- HTMLOrSVGElement -------------------------------------------------------------------

// The mixin HTMLElement, SVGElement and MathMLElement include (HTML §3.2.7):
// members of its own on each prototype. HTMLElement's nonce and autofocus
// come from the IDL's generated reflections; the other two take them here.
void install_html_or_svg_element(Realm::Internals& in, js::Object& proto, bool with_reflected)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    if (with_reflected) {
        reflect_string(in, proto, "nonce", "nonce");
        reflect_boolean(in, proto, "autofocus", "autofocus");
    }
    element_accessor(
        in, proto, "tabIndex",
        [](Realm::Internals&, dom::Element& e) -> Native {
            if (std::optional<long> const value = dom::focus::tabindex_value(e))
                return js::Value::number(static_cast<double>(*value));
            // HTML's tabIndex getter (§6.6.3): 0 for these — a summary only
            // when it is its details' summary — and -1 otherwise.
            bool focusable = e.is_html("a") || e.is_html("area") || e.is_html("button") || e.is_html("frame")
                || e.is_html("iframe") || e.is_html("input") || e.is_html("object") || e.is_html("select")
                || e.is_html("textarea") || e.is_svg("a");
            if (e.is_html("summary")) {
                dom::Node const* const parent = e.parent();
                if (parent && parent->is_element() && static_cast<dom::Element const*>(parent)->is_html("details")) {
                    for (dom::Node const* child : parent->children()) {
                        if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("summary")) {
                            focusable = child == &e;
                            break;
                        }
                    }
                }
            }
            return js::Value::number(focusable ? 0 : -1);
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<double> const number = internals.interpreter.to_number(value);
            if (!number)
                return std::nullopt;
            set_attribute(internals, e, "tabindex", js::number_to_utf8(js::Interpreter::to_integer_or_infinity(*number)));
            return js::Value::undefined();
        });
    element_getter(in, proto, "dataset", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_dataset(internals, e); });
    // focus(options) (HTML §6.6.6): the focusing steps — an element that is
    // no focusable area (not rendered, disabled, inert, with nothing to make
    // it one) is left alone, a host that delegates its focus gives it to its
    // delegate — then, unless preventScroll, scrolled into view; focusVisible
    // says whether the focus shows.
    element_method(in, proto, "focus", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        FocusOptions options;
        js::Value const given = js::argument(args, 0);
        if (given.is_object()) {
            std::optional<js::Value> const prevent = internals.interpreter.get(given, "preventScroll");
            if (!prevent)
                return std::nullopt;
            options.prevent_scroll = js::Interpreter::to_boolean(*prevent);
            std::optional<js::Value> const visible = internals.interpreter.get(given, "focusVisible");
            if (!visible)
                return std::nullopt;
            if (!visible->is_undefined())
                options.focus_visible = js::Interpreter::to_boolean(*visible);
        }
        dom::focus::Environment const env = focus_environment(internals);
        dom::Element const* target = &e;
        if (dom::ShadowRoot const* const shadow = e.shadow_root(); shadow && shadow->delegates_focus) {
            // Focus already inside the host's tree stays where it is.
            for (dom::Node const* at = focused_element(internals); at; at = at->parent_or_host()) {
                if (at == &e)
                    return js::Value::undefined();
            }
            target = dom::focus::focus_delegate(e, env);
        } else if (!dom::focus::is_focusable_area(e, env)) {
            // A label that takes no focus gives it to what it labels.
            dom::Element* const labeled = e.is_html("label") ? labeled_control(internals, e) : nullptr;
            target = labeled != nullptr && dom::focus::is_focusable_area(*labeled, env) ? labeled : nullptr;
        }
        if (target)
            move_focus(internals, target, options);
        return js::Value::undefined();
    });
    // blur() (HTML §6.6.6): the unfocusing steps — the element with the focus
    // gives it to the viewport; a host gives up a focus inside its tree.
    element_method(in, proto, "blur", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        dom::Element const* const focused = focused_element(internals);
        bool holds = focused == &e;
        // A host gives up a focus inside its shadow tree (at any depth), not
        // one on its own slotted children.
        for (dom::Node const* at = focused; at && !holds && e.shadow_root();) {
            dom::Node const& root = at->root();
            if (!root.is_shadow_root())
                break;
            at = &static_cast<dom::ShadowRoot const&>(root).host();
            holds = at == &e;
        }
        if (holds)
            move_focus(internals, nullptr);
        return js::Value::undefined();
    });
}

// --- The interfaces ---------------------------------------------------------------------

void install_options_collection(Realm::Internals& in, js::Object& collection)
{
    // HTMLOptionsCollection (§2.7.2.3): the select's own length, choice
    // and options, changed through its list of them.
    auto const with_select = [](auto const& body) {
        return [body](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            dom::Node* const select = collection_root(this_value);
            if (!select || !select->is_element() || !static_cast<dom::Element&>(*select).is_html("select"))
                return interp.throw_type_error("Illegal invocation");
            return body(internals_of(interp), static_cast<dom::Element&>(*select), args);
        };
    };
    define_getter(
        in, collection, "length",
        with_select([](Realm::Internals&, dom::Element& e, Args) -> Native { return js::Value::number(static_cast<double>(options_of(e).size())); }),
        with_select([](Realm::Internals& internals, dom::Element& e, Args args) -> Native { return set_options_length(internals, e, js::argument(args, 0)); }));
    define_getter(
        in, collection, "selectedIndex",
        with_select([](Realm::Internals& internals, dom::Element& e, Args) -> Native { return js::Value::number(selected_index_of(internals, e)); }),
        with_select([](Realm::Internals& internals, dom::Element& e, Args args) -> Native { return set_selected_index(internals, e, js::argument(args, 0)); }));
    define_operation(in.interpreter, collection, "add", 1,
        with_select([](Realm::Internals& internals, dom::Element& e, Args args) -> Native { return add_option(internals, e, args); }));
    define_operation(in.interpreter, collection, "remove", 1,
        with_select([](Realm::Internals& internals, dom::Element& e, Args args) -> Native { return remove_option(internals, e, js::argument(args, 0)); }));
}

void install_html_elements(Realm::Internals& in, js::Object& html_element)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());

    // HTMLElement.
    install_html_or_svg_element(in, html_element, false);
    element_accessor(
        in, html_element, "contentEditable",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            dom::Attr const* attribute = e.find_attribute("contenteditable");
            return internals.string(attribute ? (attribute->value.empty() ? "true" : attribute->value) : "inherit");
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> text = string_of(internals, value);
            if (!text)
                return std::nullopt;
            set_attribute(internals, e, "contenteditable", std::move(*text));
            return js::Value::undefined();
        });
    element_getter(in, html_element, "isContentEditable", [](Realm::Internals&, dom::Element& e) -> Native {
        dom::Attr const* attribute = e.find_attribute("contenteditable");
        return js::Value::boolean(attribute && (attribute->value.empty() || ascii_lower(attribute->value) == "true"));
    });
    element_accessor(
        in, html_element, "innerText",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            // Rendered text needs layout; the text content stands in.
            return internals.string(html::text_content(e));
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const text = value.is_nullish() ? std::optional<std::string>("") : string_of(internals, value);
            if (!text)
                return std::nullopt;
            replace_children_with_text(internals, e, *text);
            return js::Value::undefined();
        });
    element_accessor(
        in, html_element, "outerText",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::text_content(e)); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const text = value.is_nullish() ? std::optional<std::string>("") : string_of(internals, value);
            if (!text)
                return std::nullopt;
            dom::Node* parent = e.parent();
            if (!parent)
                return js::Value::undefined();
            dom::Text* node = e.document().create<dom::Text>();
            node->data = *text;
            parent->insert_before(*node, &e);
            remove_node(internals, e);
            return js::Value::undefined();
        });
    element_forwarding_getter(in, html_element, "style", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_style_declaration(internals, &e, false); }, "cssText");
    element_getter(in, html_element, "offsetParent", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return internals.realm.wrap_or_null(offset_parent_of(internals, e));
    });
    auto const offset = [](int which) {
        return [which](Realm::Internals& internals, dom::Element& e) -> Native {
            if (!internals.hooks.layout_box)
                return js::Value::number(0);
            std::optional<LayoutBox> const box = internals.hooks.layout_box(e);
            if (!box)
                return js::Value::number(0);
            if (which < 2)
                return js::Value::number(std::round(static_cast<double>(which == 0 ? box->width : box->height)));
            // offsetTop and offsetLeft (CSSOM View §7): the body's are 0;
            // with an offsetParent, from that box's padding edge to this
            // one's border edge; with none, from the page's origin. A body
            // that is not positioned is measured through, as every engine
            // does: a box at the top of a page with the default 8 px
            // margin is at 8, not at 0.
            dom::Element* const body = body_element(*internals.document);
            if (&e == body)
                return js::Value::number(0);
            // A box broken across columns is where its first piece is (its
            // size is that of all of them), as engines that ship measure it.
            float x = box->pieces.empty() ? box->x : box->pieces.front()[0];
            float y = box->pieces.empty() ? box->y : box->pieces.front()[1];
            dom::Element* const offset_parent = offset_parent_of(internals, e);
            // As laid out: what the boxes between the two have scrolled by is
            // no part of it.
            if (internals.hooks.element_scroll) {
                for (dom::Node* node = dom::flat_parent(e); node != nullptr && node->is_element(); node = dom::flat_parent(*node)) {
                    auto& ancestor = static_cast<dom::Element&>(*node);
                    if (ancestor.parent() && ancestor.parent()->type() == dom::NodeType::Document)
                        break;
                    if (std::optional<ElementScroll> const at = internals.hooks.element_scroll(ancestor); at && at->scrolls) {
                        x += at->x;
                        y += at->y;
                    }
                    if (&ancestor == offset_parent)
                        break;
                }
            }
            if (dom::Element* const parent = offset_parent) {
                css::ComputedStyle const* const style = internals.hooks.computed_style ? internals.hooks.computed_style(*parent) : nullptr;
                std::optional<LayoutBox> const outer
                    = parent == body && (style == nullptr || !style->contains_absolute()) ? std::nullopt : internals.hooks.layout_box(*parent);
                if (outer) {
                    float const scale = internals.hooks.device_scale > 0 ? internals.hooks.device_scale : 1.0f;
                    x -= (outer->pieces.empty() ? outer->x : outer->pieces.front()[0]) + (style ? style->border_left.width / scale : 0.0f);
                    y -= (outer->pieces.empty() ? outer->y : outer->pieces.front()[1]) + (style ? style->border_top.width / scale : 0.0f);
                }
            }
            return js::Value::number(std::round(static_cast<double>(which == 2 ? y : x)));
        };
    };
    element_getter(in, html_element, "offsetWidth", offset(0));
    element_getter(in, html_element, "offsetHeight", offset(1));
    element_getter(in, html_element, "offsetTop", offset(2));
    element_getter(in, html_element, "offsetLeft", offset(3));
    element_method(in, html_element, "click", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        if (e.has_attribute("disabled") && (e.is_html("button") || e.is_html("input") || e.is_html("select") || e.is_html("textarea")))
            return js::Value::undefined();
        // HTML §6.4.3 click(): a synthetic click, with what it sets off; one
        // already being clicked this way is not clicked again.
        auto& in_progress = clicks_in_progress();
        if (std::find(in_progress.begin(), in_progress.end(), &e) != in_progress.end())
            return js::Value::undefined();
        in_progress.push_back(&e);
        Realm::MouseInit init;
        init.trusted = false;
        dispatch_with_activation(internals, e, true, [&] { return internals.realm.dispatch_mouse_event(e, "click", init); });
        in_progress.pop_back();
        return js::Value::undefined();
    });
    // HTML §6.12.1: showPopover(options), hidePopover(), togglePopover(force
    // or options) — the options' source is the invoker, which only anchors.
    element_method(in, html_element, "showPopover", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return show_popover(internals, e, true);
    });
    element_method(in, html_element, "hidePopover", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return hide_popover_checked(internals, e, true);
    });
    element_method(in, html_element, "togglePopover", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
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
        if (e.popover_open() && force != true) {
            Native const done = hide_popover_checked(internals, e, true);
            if (!done)
                return std::nullopt;
        } else if (!e.popover_open() && force != false) {
            Native const done = show_popover(internals, e, true);
            if (!done)
                return std::nullopt;
        } else {
            // Already as asked: the validity check still answers a
            // non-popover or one out of a document.
            PopoverCheck const check = check_popover_validity(e, !e.popover_open());
            if (check.error && popover_kind(e) == PopoverKind::None)
                return internals.throw_dom_exception(check.error->first, check.error->second);
        }
        return js::Value::boolean(e.popover_open());
    });

    // One interface per tag family, and every attribute reflected from a
    // content attribute: generated from idl/html-elements.idl (see
    // generated/HtmlElements.gen.cpp). Anything not named there is an
    // HTMLElement; an unknown tag is an HTMLUnknownElement. What follows
    // here is the hand-written rest of each interface.
    install_validity(in);
    generated::install_html_element_interfaces(in);
    generated::install_reflected_attributes(in);
    auto const proto_of = [&](std::string_view name) -> js::Object& { return *in.prototype(name); };

    // The body's and frameset's WindowEventHandlers, and their onblur,
    // onerror, onfocus, onload, onresize and onscroll, are the window's
    // (HTML §8.1.8.2 "determining the target of an event handler"): read
    // and written through any body or frameset element whose node document
    // is the active one, null and inert on one in a document without a
    // window.
    for (std::string_view const name : { "HTMLBodyElement", "HTMLFrameSetElement" }) {
        js::Object& proto = proto_of(name);
        auto const forward = [&](std::string_view type) {
            element_accessor(
                in, proto, "on" + std::string(type),
                [type = std::string(type)](Realm::Internals& internals, dom::Element& e) -> Native {
                    if (&e.document() != internals.document)
                        return js::Value::null();
                    return event_handler_of(internals, internals.window_proxy(), type);
                },
                [type = std::string(type)](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                    if (&e.document() == internals.document) {
                        EventHandler handler;
                        if (value.is_object())
                            handler.function = value;
                        internals.window_handlers[type] = handler;
                    }
                    return js::Value::undefined();
                });
        };
        for (std::string_view const type : window_event_handler_types())
            forward(type);
        static constexpr std::string_view body_window_types[] = { "blur", "error", "focus", "load", "resize", "scroll", "gamepadconnected",
            "gamepaddisconnected" };
        for (std::string_view const type : body_window_types)
            forward(type);
    }

    // Anchors and areas.
    for (std::string_view const name : { "HTMLAnchorElement", "HTMLAreaElement" }) {
        js::Object& proto = proto_of(name);
        element_forwarding_getter(
            in, proto, "relList", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_token_list(internals, e, "rel"); }, "value");
        install_url_parts(in, proto);
    }
    element_accessor(
        in, proto_of("HTMLAnchorElement"), "text",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::text_content(e)); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const text = string_of(internals, value);
            if (!text)
                return std::nullopt;
            replace_children_with_text(internals, e, *text);
            return js::Value::undefined();
        });

    // Base.

    // Images.
    {
        js::Object& proto = proto_of("HTMLImageElement");
        auto const dimension = [](bool width) {
            return [width](Realm::Internals& internals, dom::Element& e) -> Native {
                if (internals.hooks.layout_box) {
                    if (std::optional<LayoutBox> const box = internals.hooks.layout_box(e))
                        return js::Value::number(std::round(static_cast<double>(width ? box->width : box->height)));
                }
                dom::Attr const* attribute = e.find_attribute(width ? "width" : "height");
                if (attribute) {
                    char* end = nullptr;
                    long const value = std::strtol(attribute->value.c_str(), &end, 10);
                    if (end != attribute->value.c_str())
                        return js::Value::number(static_cast<double>(value));
                }
                if (internals.hooks.image_size) {
                    if (auto const size = internals.hooks.image_size(e))
                        return js::Value::number(width ? size->first : size->second);
                }
                // One out of the document is the realm's to fetch (Canvas.cpp).
                if (std::optional<std::pair<int, int>> const size = realm_picture_size(internals, e))
                    return js::Value::number(width ? size->first : size->second);
                return js::Value::number(0);
            };
        };
        auto const set_dimension = [](bool width) {
            return [width](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<double> const number = internals.interpreter.to_number(value);
                if (!number)
                    return std::nullopt;
                set_attribute(internals, e, width ? "width" : "height", js::number_to_utf8(js::Interpreter::to_integer_or_infinity(*number)));
                return js::Value::undefined();
            };
        };
        element_accessor(in, proto, "width", dimension(true), set_dimension(true));
        element_accessor(in, proto, "height", dimension(false), set_dimension(false));
        auto const natural = [](bool width) {
            return [width](Realm::Internals& internals, dom::Element& e) -> Native {
                if (internals.hooks.image_size) {
                    if (auto const size = internals.hooks.image_size(e))
                        return js::Value::number(width ? size->first : size->second);
                }
                // One out of the document is the realm's to fetch (Canvas.cpp).
                if (std::optional<std::pair<int, int>> const size = realm_picture_size(internals, e))
                    return js::Value::number(width ? size->first : size->second);
                return js::Value::number(0);
            };
        };
        element_getter(in, proto, "naturalWidth", natural(true));
        element_getter(in, proto, "naturalHeight", natural(false));
        // HTML §4.8.4: complete when the element names no picture, and once
        // its picture was had or is known broken; not while it is on its way.
        element_getter(in, proto, "complete", [](Realm::Internals& internals, dom::Element& e) -> Native {
            if (!internals.hooks.image_state)
                return js::Value::boolean(true);
            return js::Value::boolean(internals.hooks.image_state(e) != ImageState::Pending);
        });
        element_getter(in, proto, "currentSrc", [](Realm::Internals& internals, dom::Element& e) -> Native {
            dom::Attr const* src = e.find_attribute("src");
            if (!src)
                return internals.string("");
            std::optional<net::Url> const url = net::parse_url(src->value, &internals.base_url());
            return internals.string(url ? url->serialize() : src->value);
        });
        element_getter(in, proto, "x", [](Realm::Internals& internals, dom::Element& e) -> Native {
            std::optional<LayoutBox> const box = client_box(internals, e);
            return js::Value::number(box ? std::round(static_cast<double>(box->x)) : 0);
        });
        element_getter(in, proto, "y", [](Realm::Internals& internals, dom::Element& e) -> Native {
            std::optional<LayoutBox> const box = client_box(internals, e);
            return js::Value::number(box ? std::round(static_cast<double>(box->y)) : 0);
        });
        // decode() (HTML §4.8.4.3): settled once the picture is had — at
        // once for one already had or known broken, else when its load or
        // error event goes out (settle_image_decodes).
        element_promise_method(in, proto, "decode", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            js::Interpreter& interp = internals.interpreter;
            bool const host_fetches = internals.hooks.image_state && &e.root() == internals.document;
            ImageState const state = host_fetches ? internals.hooks.image_state(e)
                : image_fetch_pending(internals, e) ? ImageState::Pending
                : realm_picture_size(internals, e) || (internals.hooks.image_size && internals.hooks.image_size(e)) ? ImageState::Available
                                                                                                                     : ImageState::Broken;
            if (state == ImageState::Available)
                return resolved_promise(interp, js::Value::undefined());
            if (state != ImageState::Pending)
                return rejected_promise(interp, dom_exception_value(internals, "EncodingError", "The source image cannot be decoded."));
            js::Interpreter::Roots const roots(interp);
            std::optional<js::PromiseCapability> const made
                = js::new_promise_capability(interp, js::Value::object(interp.intrinsics().promise_constructor));
            if (!made)
                return std::nullopt;
            interp.root(made->promise);
            interp.root(made->resolve);
            interp.root(made->reject);
            NodeWrapper& wrapper = wrapper_for(internals, e);
            auto* requests = static_cast<DecodeRequestsObject*>(wrapper.same_object("decode requests"));
            if (requests == nullptr) {
                requests = interp.heap().allocate<DecodeRequestsObject>();
                wrapper.keep_same_object("decode requests", requests);
            }
            requests->waiting.push_back(*made);
            return made->promise;
        });
    }

    // Inputs.
    {
        js::Object& proto = proto_of("HTMLInputElement");
        install_form_control_common(in, proto);
        install_value_accessor(in, proto);
        element_accessor(
            in, proto, "type",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                std::string type = ascii_lower(attribute_or_empty(e, "type"));
                static constexpr std::string_view known[] = { "hidden", "text", "search", "tel", "url", "email", "password", "date", "month",
                    "week", "time", "datetime-local", "number", "range", "color", "checkbox", "radio", "file", "submit", "image", "reset",
                    "button" };
                bool found = false;
                for (std::string_view const candidate : known)
                    found = found || candidate == type;
                return internals.string(found ? type : "text");
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "type", std::move(*text));
                return js::Value::undefined();
            });
        element_accessor(
            in, proto, "checked", [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::boolean(control_checked_of(internals, e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                set_checkedness(internals, e, js::Interpreter::to_boolean(value));
                return js::Value::undefined();
            });
        // A file input's FileList (§4.10.5.1.18): the files the reader chose,
        // each a File read from its disk when first read, the same list until
        // the choice changes — or the one a script assigned (a DataTransfer's
        // files); null for any other type.
        element_accessor(
            in, proto, "files",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                if (dom::forms::input_type(e) != "file")
                    return js::Value::null();
                return js::Value::object(file_list_of(internals, e));
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                if (dom::forms::input_type(e) != "file" || !value.is_object() || value.as_object()->prototype() != internals.prototype("FileList"))
                    return js::Value::undefined();
                // Its files are the input's: the ones it shows, checks and sends.
                std::vector<dom::forms::ChosenFile> files;
                if (value.as_object()->is_array()) {
                    auto const& list = static_cast<js::ArrayObject const&>(*value.as_object());
                    for (std::uint32_t i = 0; i < list.length(); ++i) {
                        js::Value const each = list.element(i);
                        if (BlobObject const* const file = each.is_object() ? dynamic_cast<BlobObject const*>(each.as_object()) : nullptr)
                            files.push_back(chosen_file_for(*file));
                    }
                }
                set_chosen_files_of(internals, e, std::move(files));
                wrapper_for(internals, e).keep_same_object("files", value.as_object());
                internals.files_list_version[&e] = chosen_files_of(internals, e).second;
                return js::Value::undefined();
            });
        element_getter(in, proto, "list", [](Realm::Internals& internals, dom::Element& e) -> Native {
            dom::Attr const* list = e.find_attribute("list");
            // The first element of that id, when it is a datalist.
            dom::Element* const named = list ? element_by_id(*internals.document, list->value) : nullptr;
            return internals.realm.wrap_or_null(named && named->is_html("datalist") ? named : nullptr);
        });
        element_accessor(
            in, proto, "indeterminate",
            [](Realm::Internals&, dom::Element& e) -> Native { return js::Value::boolean(e.document().indeterminate.contains(&e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                bool const wanted = js::Interpreter::to_boolean(value);
                if (wanted == e.document().indeterminate.contains(&e))
                    return js::Value::undefined();
                if (wanted)
                    e.document().indeterminate.insert(&e);
                else
                    e.document().indeterminate.erase(&e);
                e.mark_style_self();
                internals.realm.note_mutation();
                return js::Value::undefined();
            });
        element_accessor(
            in, proto, "valueAsNumber",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                return js::Value::number(dom::forms::value_as_number(dom::forms::input_type(e), control_value_of(internals, e)));
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<double> const number = internals.interpreter.to_number(value);
                if (!number)
                    return std::nullopt;
                if (std::isinf(*number))
                    return internals.interpreter.throw_type_error("The value is infinite.");
                std::string const type = dom::forms::input_type(e);
                bool const dated = dom::forms::date_like(type);
                if (!dated && type != "number" && type != "range")
                    return internals.throw_dom_exception("InvalidStateError", "The control has no value as a number.");
                std::string text;
                if (!std::isnan(*number))
                    text = dated ? dom::forms::date_like_text(type, *number).value_or(std::string()) : dom::forms::number_text(*number);
                set_control_value_of(internals, e, std::move(text));
                return js::Value::undefined();
            });
        // valueAsDate (§4.10.5.4): a date's, a month's first, a week's Monday,
        // or a time on 1 January 1970; null for any other type.
        element_accessor(
            in, proto, "valueAsDate",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                std::string const type = dom::forms::input_type(e);
                if (type != "date" && type != "month" && type != "week" && type != "time")
                    return js::Value::null();
                std::string const value = control_value_of(internals, e);
                double const number = type == "month" ? dom::forms::value_as_number("date", value + "-01") : dom::forms::value_as_number(type, value);
                if (std::isnan(number))
                    return js::Value::null();
                js::Interpreter& interp = internals.interpreter;
                return js::Value::object(interp.heap().allocate<js::DateObject>(interp.intrinsics().date_prototype, number));
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::string const type = dom::forms::input_type(e);
                if (type != "date" && type != "month" && type != "week" && type != "time")
                    return internals.throw_dom_exception("InvalidStateError", "The control has no value as a date.");
                std::string text;
                if (!value.is_nullish()) {
                    if (!value.is_object() || value.as_object()->class_id() != js::Object::Class::Date)
                        return internals.interpreter.throw_type_error("The value is not a Date.");
                    double const time = static_cast<js::DateObject const*>(value.as_object())->time_value();
                    if (!std::isnan(time)) {
                        text = dom::forms::date_like_text(type == "month" ? "date" : type, time).value_or(std::string());
                        if (type == "month" && text.size() > 3)
                            text.resize(text.size() - 3);
                    }
                }
                set_control_value_of(internals, e, std::move(text));
                return js::Value::undefined();
            });
        install_text_selection(in, proto);
        // A color well's own attributes (§4.10.5.1.15).
        reflect_boolean(in, proto, "alpha", "alpha");
        reflect_enum(in, proto, "colorSpace", "colorspace", { { { "limited-srgb", {} }, { "display-p3", {} } }, "limited-srgb", "limited-srgb" });
        // showPicker() (§4.10.5.4): what the control has to choose from — a
        // file input's chooser, a color well's colors, a date's calendar —
        // in a user activation only.
        element_method(in, proto, "showPicker", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            if (dom::forms::actually_disabled(e) || (e.has_attribute("readonly") && dom::forms::takes_readonly(dom::forms::input_type(e))))
                return internals.throw_dom_exception("InvalidStateError", "The control is disabled or read-only.");
            if (internals.hooks.user_activation && !internals.hooks.user_activation())
                return internals.throw_dom_exception("NotAllowedError", "showPicker() needs the reader's activation.");
            if (internals.hooks.show_picker)
                internals.hooks.show_picker(e);
            return js::Value::undefined();
        });
        // stepUp(n) and stepDown(n) (§4.10.5.4): the value moved by n of the
        // control's steps, with no event (a script's change).
        for (bool const up : { true, false }) {
            element_method(in, proto, up ? "stepUp" : "stepDown", 0, [up](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
                double count = 1;
                if (!js::argument(args, 0).is_undefined()) {
                    std::optional<double> const given = internals.interpreter.to_number(js::argument(args, 0));
                    if (!given)
                        return std::nullopt;
                    count = std::isfinite(*given) ? std::trunc(*given) : 0;
                }
                dom::forms::Stepped const stepped = dom::forms::stepped_value(e, control_value_of(internals, e), up ? count : -count);
                if (stepped.outcome == dom::forms::Stepped::Outcome::NotApplicable || stepped.outcome == dom::forms::Stepped::Outcome::NoStep)
                    return internals.throw_dom_exception("InvalidStateError", "The control has no step to move by.");
                if (stepped.outcome == dom::forms::Stepped::Outcome::Moved)
                    set_control_value_of(internals, e, stepped.value);
                return js::Value::undefined();
            });
        }
    }

    // Text areas.
    {
        js::Object& proto = proto_of("HTMLTextAreaElement");
        install_form_control_common(in, proto);
        install_value_accessor(in, proto);
        element_accessor(
            in, proto, "defaultValue", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(dom::forms::child_text(e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> const text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                replace_children_with_text(internals, e, *text);
                return js::Value::undefined();
            });
        element_getter(in, proto, "type", [](Realm::Internals& internals, dom::Element&) -> Native { return internals.string("textarea"); });
        element_getter(in, proto, "textLength", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return js::Value::number(static_cast<double>(js::utf16_from_utf8(control_value_of(internals, e)).size()));
        });
        install_text_selection(in, proto);
    }

    // Selects and options.
    {
        js::Object& proto = proto_of("HTMLSelectElement");
        install_form_control_common(in, proto);
        // showPicker() (§4.10.7): its list opened, in a user activation only.
        element_method(in, proto, "showPicker", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            if (dom::forms::actually_disabled(e))
                return internals.throw_dom_exception("InvalidStateError", "The control is disabled.");
            if (internals.hooks.user_activation && !internals.hooks.user_activation())
                return internals.throw_dom_exception("NotAllowedError", "showPicker() needs the reader's activation.");
            if (internals.hooks.show_picker)
                internals.hooks.show_picker(e);
            return js::Value::undefined();
        });
        install_value_accessor(in, proto);
        element_getter(in, proto, "type", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return internals.string(e.has_attribute("multiple") ? "select-multiple" : "select-one");
        });
        element_getter(in, proto, "options", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return same_live_collection(internals, e, "options", "HTMLOptionsCollection", collect_options, true, Naming::Options);
        });
        element_accessor(
            in, proto, "length", [](Realm::Internals&, dom::Element& e) -> Native { return js::Value::number(static_cast<double>(options_of(e).size())); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native { return set_options_length(internals, e, value); });
        element_getter(in, proto, "selectedOptions", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return same_live_collection(
                internals, e, "selectedOptions", "HTMLCollection",
                [](Realm::Internals& its, dom::Node& root, std::vector<dom::Node*>& out) {
                    for (dom::Element const* const option : selected_options_of(its, static_cast<dom::Element&>(root)))
                        out.push_back(const_cast<dom::Element*>(option));
                },
                true, Naming::Chosen);
        });
        element_accessor(
            in, proto, "selectedIndex",
            [](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::number(selected_index_of(internals, e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native { return set_selected_index(internals, e, value); });
        element_method(in, proto, "item", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            std::optional<double> const index = internals.interpreter.to_number(js::argument(args, 0));
            if (!index)
                return std::nullopt;
            std::vector<dom::Element*> const options = options_of(e);
            // (An `unsigned long`: what is not a number counts from nought.)
            std::size_t const at = to_unsigned_long(*index);
            if (at >= options.size())
                return js::Value::null();
            return js::Value::object(internals.wrap(*options[at]));
        });
        element_method(in, proto, "namedItem", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            std::optional<std::string> const name = string_of(internals, js::argument(args, 0));
            if (!name)
                return std::nullopt;
            for (dom::Element* option : options_of(e)) {
                if (attribute_or_empty(*option, "id") == *name || attribute_or_empty(*option, "name") == *name)
                    return js::Value::object(internals.wrap(*option));
            }
            return js::Value::null();
        });
        element_method(in, proto, "add", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native { return add_option(internals, e, args); });
        element_method(in, proto, "remove", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            if (!args.empty())
                return remove_option(internals, e, args[0]);
            remove_node(internals, e);
            return js::Value::undefined();
        });
        js::Object& option = proto_of("HTMLOptionElement");
        element_accessor(
            in, option, "value", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(dom::forms::option_value(e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "value", std::move(*text));
                return js::Value::undefined();
            });
        element_accessor(
            in, option, "text",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                return internals.string(dom::forms::option_text(e));
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> const text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                replace_children_with_text(internals, e, *text);
                return js::Value::undefined();
            });
        element_accessor(
            in, option, "label",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                // (An empty label is answered as it is, though the text is shown.)
                for (dom::Attr const& attribute : e.attributes()) {
                    if (attribute.namespace_uri.empty() && attribute.local_name == "label")
                        return internals.string(attribute.value);
                }
                return internals.string(dom::forms::option_text(e));
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "label", std::move(*text));
                return js::Value::undefined();
            });
        element_accessor(
            in, option, "selected",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                dom::Element const* const select = dom::forms::select_of(e);
                if (!select)
                    return js::Value::boolean(dirty_checked_of(internals, e).value_or(e.has_attribute("selected")));
                std::vector<dom::Element const*> const selected = selected_options_of(internals, *select);
                return js::Value::boolean(std::find(selected.begin(), selected.end(), &e) != selected.end());
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                dom::Element const* const select = dom::forms::select_of(e);
                bool const wanted = js::Interpreter::to_boolean(value);
                if (select && wanted && !select->has_attribute("multiple")) {
                    write_choice(internals, *select, { &e });
                    return js::Value::undefined();
                }
                set_control_checked_of(internals, e, wanted);
                // A drop-down whose choice was taken back shows its first
                // option again.
                if (select && !select->has_attribute("multiple"))
                    set_control_checked_of(internals, *select, true);
                return js::Value::undefined();
            });
        element_getter(in, option, "index", [](Realm::Internals&, dom::Element& e) -> Native {
            dom::Element const* const select = dom::forms::select_of(e);
            if (!select)
                return js::Value::number(0);
            std::vector<dom::Element const*> const options = dom::forms::select_options(*select);
            for (std::size_t i = 0; i < options.size(); ++i) {
                if (options[i] == &e)
                    return js::Value::number(static_cast<double>(i));
            }
            return js::Value::number(0);
        });
        element_getter(in, option, "form", [](Realm::Internals& internals, dom::Element& e) -> Native {
            for (dom::Node* node = e.parent(); node; node = node->parent()) {
                if (node->is_element() && static_cast<dom::Element*>(node)->is_html("form"))
                    return js::Value::object(internals.wrap(*node));
            }
            return js::Value::null();
        });
    }

    // Meters and progress bars (§4.10.13, §4.10.14): their numbers as they
    // are shown, each held within its ends.
    {
        js::Object& meter = proto_of("HTMLMeterElement");
        install_labels(in, meter);
        auto const gauge_number = [&in](js::Object& proto, std::string const& name, dom::forms::Gauge (*read)(dom::Element const&), double dom::forms::Gauge::* part) {
            element_accessor(
                in, proto, name, [read, part](Realm::Internals&, dom::Element& e) -> Native { return js::Value::number(read(e).*part); },
                [name](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                    std::optional<double> const number = internals.interpreter.to_number(value);
                    if (!number)
                        return std::nullopt;
                    if (!std::isfinite(*number))
                        return internals.interpreter.throw_type_error("The value is not a finite number.");
                    set_attribute(internals, e, name, dom::forms::number_text(*number));
                    return js::Value::undefined();
                });
        };
        gauge_number(meter, "value", dom::forms::meter_gauge, &dom::forms::Gauge::value);
        gauge_number(meter, "min", dom::forms::meter_gauge, &dom::forms::Gauge::min);
        gauge_number(meter, "max", dom::forms::meter_gauge, &dom::forms::Gauge::max);
        gauge_number(meter, "low", dom::forms::meter_gauge, &dom::forms::Gauge::low);
        gauge_number(meter, "high", dom::forms::meter_gauge, &dom::forms::Gauge::high);
        gauge_number(meter, "optimum", dom::forms::meter_gauge, &dom::forms::Gauge::optimum);
        js::Object& progress = proto_of("HTMLProgressElement");
        install_labels(in, progress);
        gauge_number(progress, "value", dom::forms::progress_gauge, &dom::forms::Gauge::value);
        element_getter(in, progress, "position", [](Realm::Internals&, dom::Element& e) -> Native {
            dom::forms::Gauge const gauge = dom::forms::progress_gauge(e);
            return js::Value::number(gauge.determinate ? gauge.position() : -1);
        });
    }

    // Buttons.
    {
        js::Object& proto = proto_of("HTMLButtonElement");
        install_form_control_common(in, proto);
        element_accessor(
            in, proto, "type",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                std::string const type = ascii_lower(attribute_or_empty(e, "type"));
                return internals.string(type == "reset" || type == "button" ? type : "submit");
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "type", std::move(*text));
                return js::Value::undefined();
            });
    }

    // Forms.
    {
        js::Object& proto = proto_of("HTMLFormElement");
        element_accessor(
            in, proto, "action",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                dom::Attr const* action = e.find_attribute("action");
                if (!action || action->value.empty())
                    return internals.string(internals.url.serialize());
                std::optional<net::Url> const url = net::parse_url(action->value, &internals.base_url());
                return internals.string(url ? url->serialize() : action->value);
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "action", std::move(*text));
                return js::Value::undefined();
            });
        element_accessor(
            in, proto, "method",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                std::string const method = ascii_lower(attribute_or_empty(e, "method"));
                return internals.string(method == "post" || method == "dialog" ? method : "get");
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "method", std::move(*text));
                return js::Value::undefined();
            });
        element_getter(in, proto, "elements", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return form_collection(internals, e);
        });
        element_getter(in, proto, "length", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return js::Value::number(static_cast<double>(form_members(internals, e).size()));
        });
        element_method(in, proto, "submit", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            submit_form(internals, e, nullptr, true);
            return js::Value::undefined();
        });
        // requestSubmit (§4.10.18.3): as a submit button would — validated and
        // announced with a submit event first; a submitter given must be a
        // submit button of this form.
        element_method(in, proto, "requestSubmit", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            dom::Element* submitter = nullptr;
            js::Value const given = js::argument(args, 0);
            if (!given.is_undefined() && !given.is_null()) {
                dom::Node* const node = internals.realm.node_of(given);
                auto* const element = node && node->is_element() ? static_cast<dom::Element*>(node) : nullptr;
                std::string const type = element ? dom::forms::attribute_lower(*element, "type") : std::string();
                bool const submit_button = element
                    && ((element->is_html("button") && type != "reset" && type != "button") || (element->is_html("input") && (type == "submit" || type == "image")));
                if (!submit_button)
                    return internals.interpreter.throw_type_error("Failed to execute 'requestSubmit' on 'HTMLFormElement': The specified element is not a submit button.");
                std::vector<dom::Node*> const controls = form_controls(internals, e);
                if (std::find(controls.begin(), controls.end(), node) == controls.end())
                    return internals.throw_dom_exception("NotFoundError", "The specified element is not owned by this form element.");
                submitter = element;
            }
            submit_form(internals, e, submitter, false);
            return js::Value::undefined();
        });
        element_method(in, proto, "reset", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            reset_form(internals, e);
            return js::Value::undefined();
        });
        for (std::string_view const name : { "checkValidity", "reportValidity" }) {
            element_method(in, proto, name, 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
                return js::Value::boolean(check_form(internals, e));
            });
        }
    }

    // Labels, fieldsets, legends, outputs.
    {
        js::Object& label = proto_of("HTMLLabelElement");
        element_getter(in, label, "control", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return internals.realm.wrap_or_null(labeled_control(internals, e));
        });
        // The form owner of what it labels, when that is form-associated.
        element_getter(in, label, "form", [](Realm::Internals& internals, dom::Element& e) -> Native {
            dom::Element* const control = labeled_control(internals, e);
            if (control == nullptr || control->is_html("meter") || control->is_html("progress"))
                return js::Value::null();
            return internals.realm.wrap_or_null(form_owner_of(internals, *control));
        });
        install_form_control_common(in, proto_of("HTMLFieldSetElement"), false);
        element_getter(in, proto_of("HTMLFieldSetElement"), "type", [](Realm::Internals& internals, dom::Element&) -> Native { return internals.string("fieldset"); });
        element_getter(in, proto_of("HTMLFieldSetElement"), "elements", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return same_live_collection(
                internals, e, "elements", "HTMLCollection",
                [](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                    std::vector<dom::Node*> descendants;
                    collect_descendants(root, descendants);
                    for (dom::Node* node : descendants) {
                        if (node->is_element() && is_listed(static_cast<dom::Element&>(*node)))
                            out.push_back(node);
                    }
                },
                false, Naming::Elements);
        });
        install_form_control_common(in, proto_of("HTMLOutputElement"));
        install_form_control_common(in, proto_of("HTMLObjectElement"), false);
        for (std::string_view const name : { "HTMLInputElement", "HTMLSelectElement", "HTMLTextAreaElement" }) {
            element_accessor(
                in, proto_of(name), "autocomplete",
                [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(autofill_said(e)); },
                [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                    std::optional<std::string> text = internals.to_utf8(value);
                    if (!text)
                        return std::nullopt;
                    set_attribute(internals, e, "autocomplete", std::move(*text));
                    return js::Value::undefined();
                });
        }
        // An output (§4.10.12): its value is its text, and what it had been
        // given before a script set the value is its default.
        js::Object& output = proto_of("HTMLOutputElement");
        element_getter(in, output, "type", [](Realm::Internals& internals, dom::Element&) -> Native { return internals.string("output"); });
        element_accessor(
            in, output, "value", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::text_content(e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> const text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                e.document().output_defaults.try_emplace(&e, html::text_content(e));
                replace_children_with_text(internals, e, *text);
                return js::Value::undefined();
            });
        element_accessor(
            in, output, "defaultValue",
            [](Realm::Internals& internals, dom::Element& e) -> Native {
                auto const it = e.document().output_defaults.find(&e);
                return internals.string(it == e.document().output_defaults.end() ? html::text_content(e) : it->second);
            },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                if (auto const it = e.document().output_defaults.find(&e); it != e.document().output_defaults.end())
                    it->second = std::move(*text);
                else
                    replace_children_with_text(internals, e, *text);
                return js::Value::undefined();
            });
        // A legend's form is its fieldset's (§4.10.16).
        element_getter(in, proto_of("HTMLLegendElement"), "form", [](Realm::Internals& internals, dom::Element& e) -> Native {
            dom::Node* const parent = e.parent();
            if (!parent || !parent->is_element() || !static_cast<dom::Element*>(parent)->is_html("fieldset"))
                return js::Value::null();
            return internals.realm.wrap_or_null(form_owner_of(internals, static_cast<dom::Element&>(*parent)));
        });
        element_getter(in, proto_of("HTMLDataListElement"), "options", [](Realm::Internals& internals, dom::Element& e) -> Native {
            return same_live_collection(
                internals, e, "options", "HTMLCollection",
                [](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                    std::vector<dom::Node*> descendants;
                    collect_descendants(root, descendants);
                    for (dom::Node* const node : descendants) {
                        if (node->is_element() && static_cast<dom::Element*>(node)->is_html("option"))
                            out.push_back(node);
                    }
                },
                false, Naming::Elements);
        });
    }

    // Scripts, styles, links, metas.
    {
        js::Object& script = proto_of("HTMLScriptElement");
        element_accessor(
            in, script, "text", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::text_content(e)); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> const text = string_of(internals, value);
                if (!text)
                    return std::nullopt;
                replace_children_with_text(internals, e, *text);
                return js::Value::undefined();
            });
        js::Object& style = proto_of("HTMLStyleElement");
        element_getter(in, style, "sheet", [](Realm::Internals& internals, dom::Element& e) -> Native { return style_sheet_of(internals, e); });
        install_style_sheet_disabled(in, style);
        js::Object& link = proto_of("HTMLLinkElement");
        element_forwarding_getter(
            in, link, "relList", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_token_list(internals, e, "rel"); }, "value");
        element_forwarding_getter(
            in, link, "sizes", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_token_list(internals, e, "sizes"); }, "value");
        element_getter(in, link, "sheet", [](Realm::Internals& internals, dom::Element& e) -> Native { return style_sheet_of(internals, e); });
    }

    // Frames, embeds, objects, canvas, media.
    {
        js::Object& iframe = proto_of("HTMLIFrameElement");
        // sandbox is a DOMTokenList that forwards a write to its value.
        element_accessor(
            in, iframe, "sandbox", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_token_list(internals, e, "sandbox"); },
            [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<std::string> text = internals.to_utf8(value);
                if (!text)
                    return std::nullopt;
                set_attribute(internals, e, "sandbox", std::move(*text));
                return js::Value::undefined();
            });
        // A frame's WindowProxy, whatever its document's origin, and its
        // document, when that has the origin of the script asking (HTML
        // §4.8.5, §4.8.7, §16.3.2); null when the element has no document here.
        for (std::string_view const name : { "HTMLIFrameElement", "HTMLFrameElement", "HTMLObjectElement" }) {
            js::Object& container = proto_of(name);
            element_getter(in, container, "contentWindow", [](Realm::Internals& internals, dom::Element& e) -> Native {
                Realm* const frame = content_realm(internals, e);
                return frame ? js::Value::object(frame->internals().window_proxy()) : js::Value::null();
            });
            element_getter(in, container, "contentDocument", [](Realm::Internals& internals, dom::Element& e) -> Native {
                Realm* const frame = content_realm(internals, e);
                if (!frame || !is_platform_object_same_origin(internals.interpreter, *frame->internals().realm_record))
                    return js::Value::null();
                return js::Value::object(frame->wrap(frame->document()));
            });
        }
        // getSVGDocument() (§4.8.5, §4.8.6, §4.8.7): the content document, when
        // it is one of the origin of the script asking and was made from an
        // image/svg+xml response; null otherwise.
        for (std::string_view const name : { "HTMLIFrameElement", "HTMLEmbedElement", "HTMLObjectElement" }) {
            element_method(in, proto_of(name), "getSVGDocument", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
                Realm* const frame = content_realm(internals, e);
                if (!frame || !is_platform_object_same_origin(internals.interpreter, *frame->internals().realm_record))
                    return js::Value::null();
                if (frame->internals().document_content_type != "image/svg+xml")
                    return js::Value::null();
                return js::Value::object(frame->wrap(frame->document()));
            });
        }
        // getContext, toDataURL and toBlob are the 2D context's (Canvas.cpp).
        js::Object& canvas = proto_of("HTMLCanvasElement");
        element_method(in, canvas, "captureStream", 0, [](Realm::Internals&, dom::Element&, Args) -> Native { return js::Value::null(); });
    }

    // Tables.
    {
        auto const rows_of = [](Realm::Internals& internals, dom::Element& e, bool own_sections_only) -> Native {
            std::vector<dom::Node*> descendants;
            collect_descendants(e, descendants);
            std::vector<dom::Node*> rows;
            for (dom::Node* node : descendants) {
                if (!node->is_element() || !static_cast<dom::Element*>(node)->is_html("tr"))
                    continue;
                // Rows of nested tables are not this table's.
                dom::Node* owner = node->parent();
                while (owner && owner != &e && !(owner->is_element() && static_cast<dom::Element*>(owner)->is_html("table")))
                    owner = owner->parent();
                if (owner == &e || (!own_sections_only && owner == nullptr))
                    rows.push_back(node);
            }
            js::Interpreter::Roots const roots(internals.interpreter);
            js::Value const list = internals.interpreter.root(node_list(internals, rows));
            list.as_object()->set_prototype(internals.prototype("HTMLCollection"));
            return list;
        };
        js::Object& table = proto_of("HTMLTableElement");
        element_getter(in, table, "rows", [rows_of](Realm::Internals& internals, dom::Element& e) -> Native { return rows_of(internals, e, true); });
        element_getter(in, table, "tBodies", [](Realm::Internals& internals, dom::Element& e) -> Native {
            std::vector<dom::Node*> bodies;
            for (dom::Node* child : e.children()) {
                if (child->is_element() && static_cast<dom::Element*>(child)->is_html("tbody"))
                    bodies.push_back(child);
            }
            return node_list(internals, bodies);
        });
        for (auto const& [property, tag] : { std::pair { "tHead", "thead" }, std::pair { "tFoot", "tfoot" }, std::pair { "caption", "caption" } }) {
            std::string const tag_name(tag);
            element_accessor(
                in, table, property,
                [tag_name](Realm::Internals& internals, dom::Element& e) -> Native {
                    for (dom::Node* child : e.children()) {
                        if (child->is_element() && static_cast<dom::Element*>(child)->is_html(tag_name))
                            return js::Value::object(internals.wrap(*child));
                    }
                    return js::Value::null();
                },
                [tag_name, property_name = std::string(property)](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                    // HTML §4.9.1: null or an element of the part's kind — a
                    // caption's type is the IDL's (TypeError), a thead's or
                    // tfoot's a HierarchyRequestError; the one there is
                    // removed, the new one put where its kind goes: a caption
                    // first, a thead before the first child that is no
                    // caption, colgroup or thead, a tfoot last.
                    dom::Node* replacement = nullptr;
                    if (!value.is_null()) {
                        NodeWrapper* const wrapper = internals.wrapper_of(value);
                        bool const fits = wrapper && wrapper->node().is_element() && static_cast<dom::Element&>(wrapper->node()).is_html(tag_name);
                        if (!fits && tag_name == "caption")
                            return internals.interpreter.throw_type_error("Failed to set the 'caption' property on 'HTMLTableElement': The provided value is not of type 'HTMLTableCaptionElement'.");
                        if (!fits)
                            return internals.throw_dom_exception("HierarchyRequestError", "The new " + property_name + " must be a " + tag_name + " element.");
                        replacement = &wrapper->node();
                    }
                    for (dom::Node* child : std::vector<dom::Node*>(e.children())) {
                        if (child->is_element() && static_cast<dom::Element*>(child)->is_html(tag_name)) {
                            remove_node(internals, *child);
                            break;
                        }
                    }
                    if (!replacement)
                        return js::Value::undefined();
                    dom::Node* before = nullptr;
                    if (tag_name == "caption") {
                        before = e.children().empty() ? nullptr : e.children().front();
                    } else if (tag_name == "thead") {
                        for (dom::Node* child : e.children()) {
                            if (!child->is_element())
                                continue;
                            auto const& section = static_cast<dom::Element const&>(*child);
                            if (!section.is_html("caption") && !section.is_html("colgroup") && !section.is_html("thead")) {
                                before = child;
                                break;
                            }
                        }
                    }
                    Native const inserted = pre_insert(internals, e, *replacement, before);
                    if (!inserted)
                        return std::nullopt;
                    return js::Value::undefined();
                });
        }
        js::Object& section = proto_of("HTMLTableSectionElement");
        element_getter(in, section, "rows", [rows_of](Realm::Internals& internals, dom::Element& e) -> Native { return rows_of(internals, e, true); });
        js::Object& row = proto_of("HTMLTableRowElement");
        element_getter(in, row, "cells", [](Realm::Internals& internals, dom::Element& e) -> Native {
            std::vector<dom::Node*> cells;
            for (dom::Node* child : e.children()) {
                if (child->is_element() && (static_cast<dom::Element*>(child)->is_html("td") || static_cast<dom::Element*>(child)->is_html("th")))
                    cells.push_back(child);
            }
            js::Interpreter::Roots const roots(internals.interpreter);
            js::Value const list = internals.interpreter.root(node_list(internals, cells));
            list.as_object()->set_prototype(internals.prototype("HTMLCollection"));
            return list;
        });
        element_getter(in, row, "rowIndex", [](Realm::Internals&, dom::Element& e) -> Native {
            dom::Node* owner_table = e.parent();
            while (owner_table && !(owner_table->is_element() && static_cast<dom::Element*>(owner_table)->is_html("table")))
                owner_table = owner_table->parent();
            if (!owner_table)
                return js::Value::number(-1);
            std::vector<dom::Node*> descendants;
            collect_descendants(*owner_table, descendants);
            int index = 0;
            for (dom::Node* node : descendants) {
                if (node == &e)
                    return js::Value::number(index);
                if (node->is_element() && static_cast<dom::Element*>(node)->is_html("tr"))
                    ++index;
            }
            return js::Value::number(-1);
        });
        element_getter(in, row, "sectionRowIndex", [](Realm::Internals&, dom::Element& e) -> Native {
            dom::Node* parent = e.parent();
            if (!parent)
                return js::Value::number(-1);
            int index = 0;
            for (dom::Node* child : parent->children()) {
                if (child == &e)
                    return js::Value::number(index);
                if (child->is_element() && static_cast<dom::Element*>(child)->is_html("tr"))
                    ++index;
            }
            return js::Value::number(-1);
        });
        js::Object& cell = proto_of("HTMLTableCellElement");
        element_getter(in, cell, "cellIndex", [](Realm::Internals&, dom::Element& e) -> Native {
            dom::Node* parent = e.parent();
            if (!parent)
                return js::Value::number(-1);
            int index = 0;
            for (dom::Node* child : parent->children()) {
                if (child == &e)
                    return js::Value::number(index);
                if (child->is_element() && (static_cast<dom::Element*>(child)->is_html("td") || static_cast<dom::Element*>(child)->is_html("th")))
                    ++index;
            }
            return js::Value::number(-1);
        });
    }

    // The rest: single attributes.
    for (std::string_view const name : { "show", "showModal" }) {
        element_method(in, proto_of("HTMLDialogElement"), name, 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            set_attribute(internals, e, "open", "");
            return js::Value::undefined();
        });
    }
    element_method(in, proto_of("HTMLDialogElement"), "close", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> result;
        if (!js::argument(args, 0).is_undefined()) {
            result = string_of(internals, args[0]);
            if (!result)
                return std::nullopt;
        }
        close_dialog(internals, e, result);
        return js::Value::undefined();
    });
    element_accessor(
        in, proto_of("HTMLDialogElement"), "returnValue",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            auto const given = internals.dialog_results.find(&e);
            return internals.string(given == internals.dialog_results.end() ? std::string() : given->second);
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> result = string_of(internals, value);
            if (!result)
                return std::nullopt;
            internals.dialog_results[&e] = std::move(*result);
            return js::Value::undefined();
        });
    element_getter(in, proto_of("HTMLTemplateElement"), "content", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return js::Value::object(internals.wrap(content_container(e)));
    });
    element_accessor(
        in, proto_of("HTMLTitleElement"), "text",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::text_content(e)); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const text = string_of(internals, value);
            if (!text)
                return std::nullopt;
            replace_children_with_text(internals, e, *text);
            return js::Value::undefined();
        });

    // The Image and Option constructors (§4.8.3, §4.10.10).
    js::NativeFunction* image = interpreter.new_native("Image", 0,
        [](js::Interpreter& interp, js::Value const&, Args) -> Native { return interp.throw_type_error("Please use the 'new' operator"); },
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            dom::Element* img = internals.document->create<dom::Element>(std::string(dom::ns::html), "img");
            for (std::size_t i = 0; i < 2 && i < args.size(); ++i) {
                if (args[i].is_undefined())
                    continue;
                std::optional<double> const number = interp.to_number(args[i]);
                if (!number)
                    return std::nullopt;
                img->attributes().push_back(dom::Attr { i == 0 ? "width" : "height", js::number_to_utf8(js::Interpreter::to_integer_or_infinity(*number)), "", "" });
            }
            return js::Value::object(internals.wrap(*img));
        });
    // A legacy factory function makes its element for new.target too (WebIDL §3.7.2).
    image->take_prototype_from_new_target();
    image->put(interpreter.key("prototype"), js::Value::object(&proto_of("HTMLImageElement")), js::frozen_attributes);
    interpreter.global()->put(interpreter.key("Image"), js::Value::object(image), js::builtin_attributes);
    js::NativeFunction* option_constructor = interpreter.new_native("Option", 0,
        [](js::Interpreter& interp, js::Value const&, Args) -> Native { return interp.throw_type_error("Please use the 'new' operator"); },
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            dom::Element* option = internals.document->create<dom::Element>(std::string(dom::ns::html), "option");
            if (!args.empty() && !args[0].is_undefined()) {
                std::optional<std::string> text = internals.to_utf8(args[0]);
                if (!text)
                    return std::nullopt;
                dom::Text* node = internals.document->create<dom::Text>();
                node->data = std::move(*text);
                option->append_child(*node);
            }
            if (args.size() > 1 && !args[1].is_undefined()) {
                std::optional<std::string> value = internals.to_utf8(args[1]);
                if (!value)
                    return std::nullopt;
                option->attributes().push_back(dom::Attr { "value", std::move(*value), "", "" });
            }
            bool const marked = args.size() > 2 && js::Interpreter::to_boolean(args[2]);
            bool const selected = args.size() > 3 && js::Interpreter::to_boolean(args[3]);
            if (marked)
                option->attributes().push_back(dom::Attr { "selected", "", "", "" });
            // Its selectedness is the fourth argument's, whatever the markup.
            if (marked != selected)
                set_control_checked_of(internals, *option, selected);
            return js::Value::object(internals.wrap(*option));
        });
    option_constructor->take_prototype_from_new_target();
    option_constructor->put(interpreter.key("prototype"), js::Value::object(&proto_of("HTMLOptionElement")), js::frozen_attributes);
    interpreter.global()->put(interpreter.key("Option"), js::Value::object(option_constructor), js::builtin_attributes);

    // The Audio constructor (HTML §4.8.11): a preload="auto" audio element,
    // its src content attribute set when the caller gave one.
    js::NativeFunction* audio_constructor = interpreter.new_native("Audio", 0,
        [](js::Interpreter& interp, js::Value const&, Args) -> Native { return interp.throw_type_error("Please use the 'new' operator"); },
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            dom::Element* audio = internals.document->create<dom::Element>(std::string(dom::ns::html), "audio");
            audio->attributes().push_back(dom::Attr { "preload", "auto", "", "" });
            if (!args.empty() && !args[0].is_undefined()) {
                std::optional<std::string> src = internals.to_utf8(args[0]);
                if (!src)
                    return std::nullopt;
                audio->attributes().push_back(dom::Attr { "src", std::move(*src), "", "" });
            }
            return js::Value::object(internals.wrap(*audio));
        });
    audio_constructor->take_prototype_from_new_target();
    audio_constructor->put(interpreter.key("prototype"), js::Value::object(&proto_of("HTMLAudioElement")), js::frozen_attributes);
    interpreter.global()->put(interpreter.key("Audio"), js::Value::object(audio_constructor), js::builtin_attributes);

    // HTMLScriptElement.supports(type) (HTML §4.12.1): the kinds of script
    // this engine runs — what a module loader asks before it takes over.
    if (std::optional<js::Value> const script_interface = interpreter.get(*interpreter.global(), interpreter.key("HTMLScriptElement"));
        script_interface && script_interface->is_object()) {
        define_operation(interpreter, *script_interface->as_object(), "supports", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            std::optional<std::string> const type = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!type)
                return std::nullopt;
            return js::Value::boolean(*type == "classic" || *type == "module" || *type == "importmap");
        });
    }
}

void install_style_sheet_disabled(Realm::Internals& in, js::Object& prototype)
{
    element_accessor(
        in, prototype, "disabled",
        [](Realm::Internals& internals, dom::Element& e) -> Native {
            js::Value const sheet = style_sheet_of(internals, e);
            if (!sheet.is_object())
                return js::Value::boolean(false);
            return internals.interpreter.get(*sheet.as_object(), internals.interpreter.key("disabled"));
        },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            js::Value const sheet = style_sheet_of(internals, e);
            if (sheet.is_object()) {
                js::Interpreter::Roots const roots(internals.interpreter);
                internals.interpreter.root(sheet);
                if (!internals.interpreter.set(*sheet.as_object(), internals.interpreter.key("disabled"), js::Value::boolean(js::Interpreter::to_boolean(value)), true))
                    return std::nullopt;
            }
            return js::Value::undefined();
        });
}

}
