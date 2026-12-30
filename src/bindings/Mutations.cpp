#include "bindings/Internal.h"
#include "bindings/NodeSupport.h"
#include "core/Unicode.h"
#include "dom/Forms.h"
#include "html/Serializer.h"
#include "ui/SourceSet.h"

#include <algorithm>
#include <string>
#include <vector>

// MutationObserver (DOM §4.3): a page asks to be told what changed in a
// part of the tree, and hears about it in one batch at the end of the turn
// rather than as each change happens.
//
// It is not only a convenience for pages. The component libraries the
// modern web is built with watch their own children with one, to know what
// has been put inside them and where it should go; a browser whose
// observer never delivers leaves those components holding nothing. An
// observer that takes registrations and says nothing is worse than none at
// all, because a page cannot tell it apart from a tree that never changed.

namespace sashfold::bindings {

namespace {

struct Registration {
    dom::Node* target = nullptr;
    bool child_list = false;
    bool attributes = false;
    bool character_data = false;
    bool subtree = false;
    bool attribute_old_value = false;
    bool character_data_old_value = false;
    bool has_attribute_filter = false;
    std::vector<std::string> attribute_filter;
};

class MutationObserverObject final : public js::Object {
public:
    MutationObserverObject(js::Object* prototype, js::RealmRecord* the_realm, js::Value the_callback)
        : Object(prototype, Class::Host)
        , made_in(the_realm)
        , callback(the_callback)
    {
    }
    js::RealmRecord* made_in; // the realm that made it
    js::RealmRecord* home_realm() const override { return made_in; }
    js::Value callback;
    std::vector<Registration> registrations;
    std::vector<js::Value> records;

    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(made_in);
        tracer.visit(callback);
        for (js::Value const& record : records)
            tracer.visit(record);
    }
    std::size_t size_in_bytes() const override
    {
        return Object::size_in_bytes() + registrations.size() * sizeof(Registration) + records.size() * sizeof(js::Value);
    }
};

// The records a callback is handed, as a plain array.
js::Value record_array(Realm::Internals& in, std::vector<js::Value> const& records)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::Roots const roots(interpreter);
    js::ArrayObject* list = interpreter.new_array();
    interpreter.root(js::Value::object(list));
    for (js::Value const& record : records)
        list->push(record);
    return js::Value::object(list);
}

std::optional<MutationObserverObject*> this_observer(js::Interpreter& interp, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* found = dynamic_cast<MutationObserverObject*>(this_value.as_object()))
            return found;
    }
    return interp.throw_type_error("Illegal invocation");
}

// Whether a registration is watching the node the change happened to: its
// own target, or a node beneath it when it asked for the subtree.
bool watches(Registration const& registration, dom::Node& node)
{
    if (registration.target == &node)
        return true;
    if (!registration.subtree)
        return false;
    for (dom::Node* ancestor = node.parent(); ancestor != nullptr; ancestor = ancestor->parent()) {
        if (ancestor == registration.target)
            return true;
    }
    return false;
}

// The realm a record for this observer is made in, when `in` is where the
// change was made: the observer's own when it is a script world's, the
// document's own realm when the change was a script world's, and otherwise
// the realm of the change, as ever.
Realm::Internals& record_realm(Realm::Internals& in, MutationObserverObject const& observer)
{
    if (auto* const maker = observer.made_in != nullptr ? static_cast<Realm*>(observer.made_in->host_defined) : nullptr) {
        if (maker->internals().world_of != nullptr && !maker->internals().ended)
            return maker->internals();
    }
    return in.main_world();
}

// Everything the observers are owed is delivered together, in a microtask,
// once per turn: a page sees one batch of what changed, not one call per
// change.
void arrange_delivery(Realm::Internals& in)
{
    if (in.agent.mutation_delivery_pending)
        return;
    in.agent.mutation_delivery_pending = true;
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::Roots const roots(interpreter);
    js::NativeFunction* deliver = interpreter.new_native("deliver mutations", 0,
        [](js::Interpreter& interp, js::Value const&, Args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            internals.agent.mutation_delivery_pending = false;
            // The list is copied first: a callback may make or drop
            // observers, and must not move the one being walked.
            std::vector<js::Object*> const observers = internals.agent.mutation_observers;
            for (js::Object* const object : observers) {
                auto* const observer = static_cast<MutationObserverObject*>(object);
                if (observer->records.empty())
                    continue;
                js::Interpreter::Roots const inner(interp);
                interp.root(js::Value::object(observer));
                // The array is made while the records are still the
                // observer's, which is what holds them: taking them out
                // first would leave them for the next collection.
                // (Each observer is handed an array of its own world's, not
                // of whichever world's script arranged the delivery.)
                Realm::Internals& array_realm = record_realm(internals, *observer);
                js::Interpreter::RealmScope const inside(interp, array_realm.realm_record);
                js::Value const list = interp.root(record_array(array_realm, observer->records));
                observer->records.clear();
                js::Value const arguments[] = { list, js::Value::object(observer) };
                array_realm.call_reporting(observer->callback, js::Value::object(observer), arguments, "MutationObserver callback");
            }
            // Then the slots whose assigned nodes changed are told (DOM
            // §4.3.3 "notify mutation observers", the signal slots): each
            // document's list is taken first, since a listener may
            // signal more.
            auto const signalled = std::move(internals.agent.slot_signal_realms);
            internals.agent.slot_signal_realms.clear();
            for (auto const& [here, realm] : signalled) {
                if (here.expired())
                    continue;
                std::vector<dom::Element*> const slots = std::move(realm->document->signal_slots);
                realm->document->signal_slots.clear();
                for (dom::Element* const slot : slots)
                    realm->realm.dispatch_event(slot, "slotchange", EventInit { true, false, false });
            }
            return js::Value::undefined();
        });
    interpreter.enqueue_microtask(js::Value::object(deliver), {});
}

// One record, and a copy of it for every observer that asked to hear about
// this change.
void queue_record(Realm::Internals& in, dom::Node& node, std::string_view type,
    std::vector<dom::Node*> const& added, std::vector<dom::Node*> const& removed, dom::Node* previous, dom::Node* next,
    std::string_view attribute_name, std::string_view attribute_namespace, std::optional<std::string> const& old_value)
{
    if (in.agent.mutation_observers.empty())
        return;
    js::Interpreter& interpreter = in.interpreter;
    bool made_any = false;
    for (js::Object* const object : in.agent.mutation_observers) {
        auto* const observer = static_cast<MutationObserverObject*>(object);
        for (Registration const& registration : observer->registrations) {
            if (!watches(registration, node))
                continue;
            if (type == "childList" && !registration.child_list)
                continue;
            if (type == "attributes") {
                if (!registration.attributes)
                    continue;
                if (registration.has_attribute_filter
                    && std::find(registration.attribute_filter.begin(), registration.attribute_filter.end(), attribute_name)
                        == registration.attribute_filter.end())
                    continue;
            }
            if (type == "characterData" && !registration.character_data)
                continue;

            js::Interpreter::Roots const roots(interpreter);
            interpreter.root(js::Value::object(observer));
            // The record is of the observer's own script world when it has
            // one, and of the document's own realm when a world's script
            // made the change: each is handed its own wrappers of the nodes.
            Realm::Internals& of = record_realm(in, *observer);
            js::Interpreter::RealmScope const inside(interpreter, of.realm_record);
            js::Heap::NoCollect const no_collect(interpreter.heap());
            js::Object* record = interpreter.heap().allocate<PlainPlatformObject>(of.prototype("MutationRecord"), of.realm_record);
            record->put(interpreter.key("type"), of.string(type), js::Enumerable);
            record->put(interpreter.key("target"), js::Value::object(of.wrap(node)), js::Enumerable);
            record->put(interpreter.key("addedNodes"), node_list(of, added), js::Enumerable);
            record->put(interpreter.key("removedNodes"), node_list(of, removed), js::Enumerable);
            record->put(interpreter.key("previousSibling"),
                previous != nullptr ? js::Value::object(of.wrap(*previous)) : js::Value::null(), js::Enumerable);
            record->put(interpreter.key("nextSibling"), next != nullptr ? js::Value::object(of.wrap(*next)) : js::Value::null(),
                js::Enumerable);
            record->put(interpreter.key("attributeName"),
                attribute_name.empty() ? js::Value::null() : of.string(attribute_name), js::Enumerable);
            record->put(interpreter.key("attributeNamespace"),
                attribute_namespace.empty() ? js::Value::null() : of.string(attribute_namespace), js::Enumerable);
            // The value before the change, for an observer that asked for it.
            bool const wanted = (type == "attributes" && registration.attribute_old_value)
                || (type == "characterData" && registration.character_data_old_value);
            record->put(interpreter.key("oldValue"), wanted && old_value ? of.string(*old_value) : js::Value::null(), js::Enumerable);
            observer->records.push_back(js::Value::object(record));
            made_any = true;
            break; // one record per observer, however many registrations match
        }
    }
    if (made_any)
        arrange_delivery(in);
}

}

// A slot of this realm's document was signalled (DOM §4.2.2.5): the realm is
// noted with the flag that says it is still here, and the delivery arranged.
void slot_change_signalled(Realm::Internals& in)
{
    auto& waiting = in.agent.slot_signal_realms;
    if (std::none_of(waiting.begin(), waiting.end(), [&in](auto const& entry) { return entry.second == &in; }))
        waiting.push_back({ in.alive, &in });
    arrange_delivery(in);
}

// --- What the tree tells it -------------------------------------------------------------

namespace {

// The length in code points of a node's text children's text, leaving out
// some of them.
std::size_t text_without(dom::Node& parent, std::vector<dom::Node*> const& left_out)
{
    std::string text;
    for (dom::Node* child : parent.children()) {
        if (child->is_text() && std::find(left_out.begin(), left_out.end(), child) == left_out.end())
            text += static_cast<dom::Text*>(child)->data;
    }
    return decode_utf8(dom::forms::normalize_newlines(std::move(text)), true).size();
}

}

namespace {

// What an extension's script puts into a page is not the page's doing, and
// the page's policy is not over it (both browsers): the addresses its
// elements name and the text of its style sheets are noted on the policy as
// let through. Its scripts' too, which the extension's own policy is over
// where it has one (Internals::prepare_script).
void note_given(Realm::Internals& in, dom::Element const& element)
{
    net::ContentSecurityPolicy& policy = *in.main_world().hooks.policy;
    auto const address = [&](std::string_view attribute) {
        dom::Attr const* const written = element.find_attribute(attribute);
        if (std::optional<net::Url> const url = written ? net::parse_url(written->value, &in.main_world().base_url()) : std::nullopt)
            policy.exempt(*url);
    };
    address("src");
    if (element.is_html("link") || !element.is_html())
        address("href");
    if (element.is_html("object"))
        address("data");
    if (element.is_html("video"))
        address("poster");
    if (dom::Attr const* const several = element.find_attribute("srcset")) {
        for (ui::ImageCandidate const& candidate : ui::parse_srcset(several->value, &in.main_world().base_url()))
            policy.exempt(candidate.url);
    }
    if (element.local_name() == "style")
        policy.exempt_inline(net::InlineKind::Style, html::text_content(element));
    if (element.local_name() == "script" && !in.hooks.page_judges_inline_scripts)
        policy.exempt_inline(net::InlineKind::Script, html::text_content(element));
}

// (A world the page's policy is over as well gives nothing of its own.)
bool gives(Realm::Internals& in, dom::Node const& node)
{
    return &in.main_world() != &in && in.hooks.policy == nullptr && in.main_world().hooks.policy != nullptr && &node.document() == in.document;
}

void note_given_tree(Realm::Internals& in, dom::Node const& node)
{
    if (node.is_element()) {
        note_given(in, static_cast<dom::Element const&>(node));
        if (dom::ShadowRoot const* const shadow = static_cast<dom::Element const&>(node).shadow_root())
            note_given_tree(in, *shadow);
    }
    for (dom::Node const* const child : node.children())
        note_given_tree(in, *child);
}

// The style or script element a text is in.
dom::Element const* text_holder(dom::Node const* parent)
{
    if (!parent || !parent->is_element())
        return nullptr;
    auto const& element = static_cast<dom::Element const&>(*parent);
    return element.local_name() == "style" || element.local_name() == "script" ? &element : nullptr;
}

}

void mutation_children_changed(Realm::Internals& in, dom::Node& parent, std::vector<dom::Node*> const& added,
    std::vector<dom::Node*> const& removed, dom::Node* previous, dom::Node* next)
{
    if (added.empty() && removed.empty())
        return;
    if (gives(in, parent) && parent.is_connected()) {
        for (dom::Node const* const node : added)
            note_given_tree(in, *node);
        if (dom::Element const* const holder = text_holder(&parent))
            note_given(in, *holder);
    }
    // A textarea's text is its value until the reader edits it.
    if (parent.is_element() && static_cast<dom::Element&>(parent).is_html("textarea")) {
        // Children taken away and others put in at once (textContent, the
        // defaultValue setter) took the text away first: what is held within
        // the text without them is held within the new text.
        if (!removed.empty() && !added.empty())
            clamp_text_selection_to(in, static_cast<dom::Element&>(parent), text_without(parent, added));
        clamp_text_selection(in, static_cast<dom::Element&>(parent));
    }
    queue_record(in, parent, "childList", added, removed, previous, next, {}, {}, std::nullopt);
}

void mutation_attribute_changed(Realm::Internals& in, dom::Element& element, std::string_view namespace_uri,
    std::string_view local_name, std::optional<std::string> const& old_value)
{
    if (gives(in, element)) {
        note_given(in, element);
        // Its style attribute is as one element.style wrote.
        if (namespace_uri.empty() && local_name == "style") {
            for (dom::Attr& attribute : element.attributes()) {
                if (attribute.namespace_uri.empty() && attribute.local_name == "style")
                    attribute.from_cssom = true;
            }
        }
    }
    // An input's value attribute or type changes its value: the selection
    // is held within it, and a type that newly takes a selection starts it
    // at the start (§4.10.5, the type attribute's steps).
    if (namespace_uri.empty() && element.is_html("input")) {
        if (local_name == "value") {
            clamp_text_selection(in, element);
        } else if (local_name == "type") {
            bool const was = dom::forms::selection_applies_to_type(ascii_lower(old_value.value_or("text")));
            clamp_text_selection(in, element, !was && dom::forms::selection_applies(element));
        }
    }
    queue_record(in, element, "attributes", {}, {}, nullptr, nullptr, local_name, namespace_uri, old_value);
}

void mutation_character_data_changed(Realm::Internals& in, dom::Node& node, std::optional<std::string> const& old_value)
{
    if (dom::Element const* const holder = text_holder(node.parent()); holder && gives(in, node) && node.is_connected())
        note_given(in, *holder);
    if (dom::Node* const parent = node.parent(); parent && parent->is_element() && static_cast<dom::Element*>(parent)->is_html("textarea"))
        clamp_text_selection(in, *static_cast<dom::Element*>(parent));
    queue_record(in, node, "characterData", {}, {}, nullptr, nullptr, {}, {}, old_value);
}

void trace_mutation_observers(Realm::Internals const& in, js::Tracer& tracer)
{
    for (js::Object* const observer : in.agent.mutation_observers)
        tracer.visit(observer);
}

void drop_mutation_observers_of(Realm::Internals& in)
{
    std::erase_if(in.agent.mutation_observers, [&in](js::Object* const observer) {
        return static_cast<MutationObserverObject*>(observer)->made_in == in.realm_record;
    });
}

void install_mutation_observer(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    define_interface(in, "MutationRecord", nullptr);
    js::Object* proto = define_interface(in, "MutationObserver", nullptr,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            js::Value const callback = js::argument(args, 0);
            if (!js::Interpreter::is_callable(callback))
                return interp.throw_type_error("Failed to construct 'MutationObserver': parameter 1 is not of type 'Function'.");
            Realm::Internals& internals = internals_of(interp);
            return js::Value::object(interp.heap().allocate<MutationObserverObject>(internals.prototype("MutationObserver"), internals.realm_record, callback));
        },
        1);

    define_operation(interpreter, *proto, "observe", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<MutationObserverObject*> const observer = this_observer(interp, this_value);
        if (!observer)
            return std::nullopt;
        std::optional<dom::Node*> const target = this_node(interp, js::argument(args, 0));
        if (!target)
            return std::nullopt;
        Registration registration;
        registration.target = *target;
        js::Value const options = js::argument(args, 1);
        // Whether the page named the option at all, which the rules below
        // turn on as much as its value: `{ attributeOldValue: false }` asks
        // for attributes, because it spoke of them (DOM §4.3.1).
        bool said_attributes = false;
        bool said_character_data = false;
        bool said_attribute_old_value = false;
        bool said_character_data_old_value = false;
        auto const flag = [&](char const* name, bool& into, bool* said = nullptr) -> bool {
            if (!options.is_object())
                return true;
            std::optional<js::Value> const found = interp.get(*options.as_object(), interp.key(name));
            if (!found)
                return false;
            if (found->is_undefined())
                return true;
            into = js::Interpreter::to_boolean(*found);
            if (said != nullptr)
                *said = true;
            return true;
        };
        if (!flag("childList", registration.child_list) || !flag("subtree", registration.subtree)
            || !flag("attributes", registration.attributes, &said_attributes)
            || !flag("characterData", registration.character_data, &said_character_data)
            || !flag("attributeOldValue", registration.attribute_old_value, &said_attribute_old_value)
            || !flag("characterDataOldValue", registration.character_data_old_value, &said_character_data_old_value))
            return std::nullopt;
        bool said_attribute_filter = false;
        if (options.is_object()) {
            std::optional<js::Value> const filter = interp.get(*options.as_object(), interp.key("attributeFilter"));
            if (!filter)
                return std::nullopt;
            if (!filter->is_undefined())
                said_attribute_filter = true;
            if (filter->is_object()) {
                registration.has_attribute_filter = true;
                std::optional<js::Value> const length = interp.get(*filter->as_object(), interp.key("length"));
                if (!length)
                    return std::nullopt;
                std::optional<double> const count = interp.to_number(*length);
                if (!count)
                    return std::nullopt;
                for (std::size_t i = 0; i < static_cast<std::size_t>(std::max(0.0, *count)); ++i) {
                    std::optional<js::Value> const entry = interp.get(*filter->as_object(), js::PropertyKey::index(i));
                    if (!entry)
                        return std::nullopt;
                    std::optional<std::string> const text = internals.to_utf8(*entry);
                    if (!text)
                        return std::nullopt;
                    registration.attribute_filter.push_back(*text);
                }
            }
        }
        // Naming the old value or a filter asks for attributes themselves,
        // unless the page said otherwise; and having said otherwise while
        // asking for either is a contradiction, not a default.
        if ((said_attribute_old_value || said_attribute_filter) && !said_attributes)
            registration.attributes = true;
        if (said_character_data_old_value && !said_character_data)
            registration.character_data = true;
        if (!registration.child_list && !registration.attributes && !registration.character_data) {
            return interp.throw_type_error(
                "Failed to execute 'observe' on 'MutationObserver': the options must ask for childList, attributes or characterData.");
        }
        if (!registration.attributes && (registration.attribute_old_value || said_attribute_filter)) {
            return interp.throw_type_error(
                "Failed to execute 'observe' on 'MutationObserver': attributes were asked about but not asked for.");
        }
        if (!registration.character_data && registration.character_data_old_value) {
            return interp.throw_type_error(
                "Failed to execute 'observe' on 'MutationObserver': character data was asked about but not asked for.");
        }
        // Observing the same node again replaces what was asked before.
        auto& registrations = (*observer)->registrations;
        std::erase_if(registrations, [&](Registration const& already) { return already.target == *target; });
        registrations.push_back(std::move(registration));
        std::vector<js::Object*>& watching = internals.agent.mutation_observers;
        if (std::find(watching.begin(), watching.end(), *observer) == watching.end())
            watching.push_back(*observer);
        return js::Value::undefined();
    });

    define_operation(interpreter, *proto, "disconnect", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<MutationObserverObject*> const observer = this_observer(interp, this_value);
        if (!observer)
            return std::nullopt;
        (*observer)->registrations.clear();
        (*observer)->records.clear();
        std::erase(internals.agent.mutation_observers, static_cast<js::Object*>(*observer));
        return js::Value::undefined();
    });

    define_operation(interpreter, *proto, "takeRecords", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<MutationObserverObject*> const observer = this_observer(interp, this_value);
        if (!observer)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        interp.root(this_value);
        // Made while the records are still the observer's, which is what
        // holds them against a collection.
        js::Value const list = record_array(internals, (*observer)->records);
        (*observer)->records.clear();
        return list;
    });
}

}
