#include "bindings/Internal.h"
#include "svg/Smil.h"

#include "bindings/Fetching.h"

#include "core/Ascii.h"
#include "core/TraceClock.h"
#include "core/Unicode.h"
#include "html/DocumentBase.h"
#include "html/Serializer.h"
#include "js/Module.h"
#include "js/Regex.h"
#include "js/Strings.h"
#include "platform/Memory.h"
#include "platform/ScriptThread.h"
#include "wasm/Types.h"
#include "xml/Parser.h"

#include <algorithm>
#include <iterator>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::bindings {

namespace {

// Every wrapper in a tree, and in its templates' contents (below, with the roots).
void trace_tree(dom::Node const& node, js::Tracer& tracer);

}

// --- Host object tracing ------------------------------------------------------

void EventTargetObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    for (ListenerEntry const& entry : listeners) {
        tracer.visit(entry.listener.callback);
        tracer.visit(entry.listener.signal);
    }
    for (auto const& [type, handler] : handlers)
        tracer.visit(handler.function);
}

NodeWrapper::NodeWrapper(js::Object* prototype, js::RealmRecord& record, dom::Node& node)
    : EventTargetObject(prototype)
    , m_record(&record)
    , m_node(&node)
{
}

NodeWrapper::~NodeWrapper()
{
    // The node outlives every wrapper (the realm goes before its documents),
    // so the slot can be cleared for the next script that reaches the node.
    if (m_node && m_world) {
        if (auto const kept = m_world->find(m_node); kept != m_world->end() && kept->second == this)
            m_world->erase(kept);
    } else if (m_node && m_node->wrapper == this) {
        m_node->wrapper = nullptr;
    }
}

js::Value NodeWrapper::form_item(js::PropertyKey const& key) const
{
    if (!m_form || m_node == nullptr || key.is_symbol())
        return js::Value::undefined();
    auto& form = static_cast<dom::Element&>(*m_node);
    js::Heap::NoCollect const guard(*heap()); // what it makes, the caller has not rooted
    if (key.is_index()) {
        std::vector<dom::Node*> const& members = form_members(realm().internals(), form);
        return key.as_index() < members.size() ? js::Value::object(realm().internals().wrap(*members[key.as_index()])) : js::Value::undefined();
    }
    if (js::Object::get_own_property(key))
        return js::Value::undefined(); // what a script set on it before
    return form_named_item(realm().internals(), form, key.as_atom()->to_utf8());
}

std::optional<js::PropertyDescriptor> NodeWrapper::get_own_property(js::PropertyKey const& key) const
{
    if (js::Value const found = form_item(key); !found.is_undefined())
        return js::PropertyDescriptor::data(found, key.is_index() ? js::Enumerable | js::Configurable : js::Configurable);
    return EventTargetObject::get_own_property(key);
}

std::optional<js::Value> NodeWrapper::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    if (js::Value const found = form_item(key); !found.is_undefined())
        return found;
    return EventTargetObject::get(interpreter, key, receiver);
}

bool NodeWrapper::has_property(js::PropertyKey const& key) const
{
    return !form_item(key).is_undefined() || EventTargetObject::has_property(key);
}

std::optional<bool> NodeWrapper::set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver)
{
    if (m_form && !key.is_symbol() && (key.is_index() || !form_item(key).is_undefined()))
        return false;
    return EventTargetObject::set(interpreter, key, value, receiver);
}

bool NodeWrapper::define_own_property(js::PropertyKey const& key, js::PropertyDescriptor const& descriptor)
{
    if (m_form && !key.is_symbol() && (key.is_index() || !form_item(key).is_undefined()))
        return false;
    return EventTargetObject::define_own_property(key, descriptor);
}

bool NodeWrapper::delete_property(js::PropertyKey const& key)
{
    if (!form_item(key).is_undefined())
        return false;
    return EventTargetObject::delete_property(key);
}

std::vector<js::PropertyKey> NodeWrapper::own_keys() const
{
    std::vector<js::PropertyKey> own = EventTargetObject::own_keys();
    if (!m_form || m_node == nullptr)
        return own;
    js::Heap::NoCollect const guard(*heap());
    auto& form = static_cast<dom::Element&>(*m_node);
    std::vector<js::PropertyKey> keys;
    for (std::size_t i = 0; i < form_members(realm().internals(), form).size(); ++i)
        keys.push_back(js::PropertyKey::index(static_cast<std::uint32_t>(i)));
    for (std::string const& name : form_names(realm().internals(), form)) {
        js::PropertyKey const key = heap()->key(name);
        if (!js::Object::get_own_property(key))
            keys.push_back(key);
    }
    keys.insert(keys.end(), own.begin(), own.end());
    return keys;
}

namespace {

// What a node keeps with its wrapper that is the node's own state and not
// an object of one world's: a media element's playback, a canvas's picture
// and context, an image's decodes. Every world's scripts act on the one.
bool is_shared_state(std::string_view attribute)
{
    return attribute == "media state" || attribute == "canvas state" || attribute == "canvas picture" || attribute == "decode requests";
}

}

js::Object* NodeWrapper::same_object(std::string_view attribute) const
{
    if (m_world && m_node && is_shared_state(attribute))
        return wrapper_for(realm().internals().main_world(), *m_node).same_object(attribute);
    for (auto const& [name, object] : m_same_objects) {
        if (name == attribute)
            return object;
    }
    return nullptr;
}

void NodeWrapper::keep_same_object(std::string_view attribute, js::Object* object)
{
    if (m_world && m_node && is_shared_state(attribute)) {
        wrapper_for(realm().internals().main_world(), *m_node).keep_same_object(attribute, object);
        return;
    }
    // A second keep of the same name replaces the first (a file input given
    // another FileList).
    for (auto& kept : m_same_objects) {
        if (kept.first == attribute) {
            kept.second = object;
            return;
        }
    }
    m_same_objects.emplace_back(std::string(attribute), object);
}

void NodeWrapper::trace(js::Tracer& tracer)
{
    EventTargetObject::trace(tracer);
    tracer.visit(m_record);
    for (auto const& kept : m_same_objects)
        tracer.visit(kept.second);
    // A world's wrappers are kept by the world itself, every one of them.
    if (!m_node || m_world)
        return;
    // A detached subtree lives as long as a wrapper into it is reachable
    // (ADR 0001 §3): reaching any node of it keeps its root's wrapper, and a
    // document a script made keeps that document's wrapper. The connected
    // tree is marked by the realm as one root.
    // The root is the one past every shadow root: a shadow tree lives
    // and dies with its host's tree.
    dom::Node& root = m_node->shadow_including_root();
    if (&root != &realm().document() && root.wrapper && root.wrapper != this)
        tracer.visit(root.wrapper);
    // And the root of a detached subtree keeps every wrapper in it, as the
    // realm keeps every wrapper of the connected tree: a wrapper is where a
    // node's expandos live, and an upgraded custom element's class. A
    // template stamped into a fragment and configured before it is inserted
    // must not lose what was set on its elements to a collection that runs
    // in between.
    // A shadow root does the same for its own tree: the component that
    // made it may hold the root and nothing else.
    if ((&root == m_node || m_node->is_shadow_root()) && &root != &realm().document())
        trace_tree(*m_node, tracer);
}

void EventObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(target);
    tracer.visit(current_target);
    tracer.visit(made_in);
    tracer.visit(original);
    for (auto const& [realm, view] : views)
        tracer.visit(view);
    tracer.visit(copied_detail);
    for (PathEntry const& entry : path) {
        tracer.visit(entry.invocation_target);
        tracer.visit(entry.shadow_adjusted_target);
        tracer.visit(entry.related_target);
    }
    tracer.visit(related_target);
    tracer.visit(detail_value);
    tracer.visit(source_value);
    tracer.visit(ports);
    tracer.visit(promise_value);
    tracer.visit(target_ranges);
    for (js::Value const& member : members)
        tracer.visit(member);
}

void ElementBackedObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(wrapper);
}

Realm::Internals& TokenListObject::internals() const { return wrapper->realm().internals(); }
Realm::Internals& DatasetObject::internals() const { return wrapper->realm().internals(); }

Realm::Internals& StyleDeclarationObject::internals() const
{
    return wrapper ? wrapper->realm().internals() : static_cast<Realm*>(record->host_defined)->internals();
}

void StyleDeclarationObject::trace(js::Tracer& tracer)
{
    ElementBackedObject::trace(tracer);
    tracer.visit(record);
    tracer.visit(owner_rule);
}

void StorageObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(m_realm);
}

void PlainPlatformObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(m_realm);
}

void UrlObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(search_params);
}

void SearchParamsObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(owner);
}

// --- Small helpers --------------------------------------------------------------

std::string ascii_lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string ascii_upper(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

static bool is_html_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

std::vector<std::string> split_tokens(std::string_view text)
{
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && is_html_space(text[i]))
            ++i;
        std::size_t const start = i;
        while (i < text.size() && !is_html_space(text[i]))
            ++i;
        if (i > start)
            tokens.emplace_back(text.substr(start, i - start));
    }
    return tokens;
}

std::string join_tokens(std::vector<std::string> const& tokens)
{
    std::string out;
    for (std::string const& token : tokens) {
        if (!out.empty())
            out += ' ';
        out += token;
    }
    return out;
}

std::uint32_t to_unsigned_long(double number)
{
    if (std::isnan(number) || std::isinf(number))
        return 0;
    double integer = std::fmod(std::trunc(number), 4294967296.0);
    if (integer < 0)
        integer += 4294967296.0;
    return static_cast<std::uint32_t>(integer);
}

std::string attribute_or_empty(dom::Element const& element, std::string_view name)
{
    dom::Attr const* attribute = element.find_attribute(name);
    return attribute ? attribute->value : std::string();
}

namespace {

// An attribute a script wrote is a mutation; an iframe's src or srcdoc, or a
// frame's src, in no namespace, navigates its frame (HTML §4.8.5, "process
// the iframe attributes", and §16.3.2, "process the frame attributes"),
// though not to what it already shows from those very attributes (see
// navigate_frame); a src beside an srcdoc names nothing. The name attribute
// is not read again: a navigable's target name is its container's name as
// the navigable is created.
// Whether an attribute reaches the page's layout only through the styles:
// layout reads the attributes of images, controls, tables, frames, media,
// lists, details and the SVG and MathML elements itself, the sheets are
// collected from the head's elements' attributes, and a slot
// assignment or a popover or dialog opening moves boxes; any other
// attribute (a class, a data- or aria- attribute, any attribute of a plain
// or custom element) changes only what the selectors match, which the
// restyle then says (css::RestyleOutcome::layout).
static bool reaches_layout_through_styles_alone(dom::Element const& element, std::string_view namespace_uri, std::string_view local_name)
{
    if (!namespace_uri.empty() || element.namespace_uri() != dom::ns::html)
        return false;
    if (local_name == "slot" || local_name == "popover" || local_name == "open" || (local_name == "name" && element.is_slot()))
        return false;
    static constexpr std::string_view reads_its_own[] = {
        "img", "input", "textarea", "select", "option", "optgroup", "button", "table", "caption", "colgroup", "col",
        "thead", "tbody", "tfoot", "tr", "td", "th", "iframe", "frame", "frameset", "embed", "object", "video", "audio",
        "canvas", "picture", "source", "details", "summary", "dialog", "ol", "ul", "li", "menu", "dir", "meter",
        "progress", "br", "hr", "font", "marquee", "pre", "listing", "xmp", "area", "map", "fieldset", "legend", "slot",
        "body", "html",
        // What the page's sheets and fonts are collected from: a link's href
        // or media, a style's media, a base's href.
        "link", "style", "meta", "base", "script", "noscript", "head", "title", "template",
    };
    std::string const& name = element.local_name();
    return std::find(std::begin(reads_its_own), std::end(reads_its_own), name) == std::end(reads_its_own);
}

void attribute_written(Realm::Internals& in, dom::Element& element, std::string_view namespace_uri, std::string_view local_name,
    std::optional<std::string> const& old_value)
{
    // An element outside the document draws nothing: its attributes move no box.
    if (element.is_connected()) {
        in.realm.note_mutation();
        if (reaches_layout_through_styles_alone(element, namespace_uri, local_name))
            ++in.style_mutations;
    }
    // What a SMIL animation element says changed: what it animates is
    // brought up to date at once, for a script that reads the target next.
    if (in.document->smil && &element.document() == in.document && element.is_connected()
        && svg::SmilTimeline::is_animation_element(element)) {
        svg::SmilTimeline& timeline = *svg::SmilTimeline::find(*in.document);
        if (timeline.started() && timeline.update(in.now() / 1000)) {
            ++in.mutations;
            ++in.style_mutations;
        }
    }
    // An observer hears of every attribute, of any namespace, with the value
    // it had before (DOM §4.9.3 "handle attribute changes").
    mutation_attribute_changed(in, element, namespace_uri, local_name, old_value);
    if (!namespace_uri.empty()) {
        // An SVG image's source may still be written as xlink:href.
        if (local_name == "href" && element.is_svg("image"))
            image_source_changed(in, element);
        return;
    }
    // A custom element watching this attribute hears of it next, old value
    // and new: a component that compares the two ignores a change that
    // reports none, so a removal must say what was removed.
    custom_element_attribute_changed(in, element, local_name, old_value);
    // A form-associated custom element's form or disabled state may follow.
    if (local_name == "disabled" || local_name == "form" || local_name == "id")
        form_associated_check(in);
    // An element's slot, and a slot's name, decide which slot shows what
    // (DOM §4.9 and HTML §4.12.4, the attribute change steps).
    if (local_name == "slot")
        dom::slot_attribute_changed(element);
    else if (local_name == "name" && element.is_slot())
        dom::slot_name_changed(element);
    window_handler_attribute_written(in, element, local_name);
    if (local_name == "content" || local_name == "http-equiv")
        in.main_world().meta_refresh(element);
    if (local_name == "open" && element.is_html("details"))
        details_open_written(in, element, old_value.has_value());
    if (local_name == "form" && !element.document().parser_form_owners.empty())
        element.document().parser_form_owners.erase(&element); // it names its form itself now, or none
    if (local_name == "type" || local_name == "selected" || local_name == "checked")
        control_attribute_changed(in, element, local_name, old_value);
    if (local_name == "open" && element.is_html("dialog"))
        dialog_open_written(in, element, old_value.has_value());
    if (local_name == "popovertarget" || local_name == "commandfor")
        element_reference_written(element, local_name);
    if (local_name == "popover")
        popover_attribute_written(in, element, old_value);
    switch (container_kind(element)) {
    case ContainerKind::IFrame:
        if (local_name == "loading") {
            if (Realm::Internals* const owner = in.realm_of(element.document()); owner && !loads_lazily(element))
                owner->resume_lazy_frame(element);
            return;
        }
        if (local_name == "src")
            in.judge_source(element);
        if (local_name == "srcdoc" || (local_name == "src" && !element.find_attribute("srcdoc")))
            in.schedule_frame_navigation(element, FrameNavigation {});
        return;
    case ContainerKind::Frame:
        if (local_name == "src") {
            in.judge_source(element);
            in.schedule_frame_navigation(element, FrameNavigation {});
        }
        return;
    case ContainerKind::Object:
        // What an object represents is decided again when its data attribute
        // is set, changed or removed, and when its type changes while it has
        // no data, in both cases while it has no classid (§4.8.7).
        if (!element.find_attribute("classid")
            && (local_name == "data" || (local_name == "type" && !element.find_attribute("data"))))
            in.schedule_embedder_update(element);
        return;
    case ContainerKind::Embed:
        // An embed runs its setup steps again when its src or type changes
        // (§4.8.6).
        if (local_name == "src" || local_name == "type")
            in.schedule_embedder_update(element);
        return;
    case ContainerKind::None:
        if ((local_name == "src" || local_name == "srcset" || local_name == "sizes") && element.is_html("img"))
            image_source_changed(in, element);
        else if (local_name == "href" && element.is_svg("image"))
            image_source_changed(in, element);
        else if (local_name == "src")
            media_src_changed(in, element);
        else if (local_name == "preload" || local_name == "autoplay")
            media_preload_changed(in, element);
        else if ((local_name == "width" || local_name == "height") && element.is_html("canvas"))
            canvas_size_changed(in, element);
        return;
    }
}

// Erases an attribute, then reports it written by its namespace and local
// name, copied first: the erase moves the attributes after it.
void erase_attribute(Realm::Internals& in, dom::Element& element, std::vector<dom::Attr>::iterator it)
{
    std::string const namespace_uri = it->namespace_uri;
    std::string const local_name = it->local_name;
    std::string old_value = std::move(it->value);
    element.attributes().erase(it);
    attribute_let_go(element, namespace_uri, local_name, old_value);
    attribute_written(in, element, namespace_uri, local_name, old_value);
}

} // namespace

void set_attribute(Realm::Internals& in, dom::Element& element, std::string_view name, std::string value)
{
    for (dom::Attr& attribute : element.attributes()) {
        if (attribute.has_qualified_name(name)) {
            std::string const old_value = std::exchange(attribute.value, std::move(value));
            attribute.from_cssom = false; // set by a script as text: inline style again
            // The hooks may run script that changes the attributes, so the
            // names are copied before the reference could move.
            std::string const namespace_uri = attribute.namespace_uri;
            std::string const local_name = attribute.local_name;
            attribute_written(in, element, namespace_uri, local_name, old_value);
            return;
        }
    }
    element.attributes().push_back(dom::Attr { std::string(name), std::move(value), "", "" });
    std::string const local_name = element.attributes().back().local_name;
    attribute_written(in, element, "", local_name, std::nullopt);
}

bool remove_attribute(Realm::Internals& in, dom::Element& element, std::string_view name)
{
    auto& attributes = element.attributes();
    auto const it = std::find_if(attributes.begin(), attributes.end(),
        [name](dom::Attr const& attribute) { return attribute.has_qualified_name(name); });
    if (it == attributes.end())
        return false;
    erase_attribute(in, element, it);
    return true;
}

void set_attribute_ns(Realm::Internals& in, dom::Element& element, std::string_view namespace_uri, std::string_view prefix,
    std::string_view local_name, std::string value)
{
    for (dom::Attr& attribute : element.attributes()) {
        if (attribute.namespace_uri == namespace_uri && attribute.local_name == local_name) {
            std::string const old_value = std::exchange(attribute.value, std::move(value));
            attribute.from_cssom = false;
            attribute_written(in, element, std::string(namespace_uri), std::string(local_name), old_value);
            return;
        }
    }
    element.attributes().push_back(dom::Attr { std::string(local_name), std::move(value), std::string(prefix), std::string(namespace_uri) });
    attribute_written(in, element, std::string(namespace_uri), std::string(local_name), std::nullopt);
}

bool remove_attribute_ns(Realm::Internals& in, dom::Element& element, std::string_view namespace_uri, std::string_view local_name)
{
    auto& attributes = element.attributes();
    auto const it = std::find_if(attributes.begin(), attributes.end(), [namespace_uri, local_name](dom::Attr const& attribute) {
        return attribute.namespace_uri == namespace_uri && attribute.local_name == local_name;
    });
    if (it == attributes.end())
        return false;
    erase_attribute(in, element, it);
    return true;
}

ContainerKind container_kind(dom::Element const& element)
{
    if (element.is_html("iframe"))
        return ContainerKind::IFrame;
    if (element.is_html("frame"))
        return ContainerKind::Frame;
    if (element.is_html("object"))
        return ContainerKind::Object;
    if (element.is_html("embed"))
        return ContainerKind::Embed;
    return ContainerKind::None;
}

dom::Attr const* container_srcdoc(dom::Element const& element)
{
    return container_kind(element) == ContainerKind::IFrame ? element.find_attribute("srcdoc") : nullptr;
}

std::string frame_source(dom::Element const& container, net::Url const& base)
{
    if (dom::Attr const* const srcdoc = container_srcdoc(container))
        return "srcdoc:" + srcdoc->value;
    dom::Attr const* const src = container.find_attribute("src");
    if (!src || src->value.empty())
        return "";
    std::optional<net::Url> const url = net::parse_url(src->value, &base);
    if (!url || url->scheme == "about")
        return "";
    return "src:" + url->serialize();
}

std::uint32_t parse_sandboxing_directive(std::string_view text)
{
    std::vector<std::string> tokens;
    for (std::string const& token : split_tokens(text))
        tokens.push_back(ascii_lower(token));
    auto const has = [&tokens](std::string_view token) { return std::find(tokens.begin(), tokens.end(), token) != tokens.end(); };
    std::uint32_t flags = sandboxing::navigation | sandboxing::document_domain;
    if (!has("allow-popups"))
        flags |= sandboxing::auxiliary_navigation;
    if (!has("allow-top-navigation"))
        flags |= sandboxing::top_navigation;
    if (!has("allow-top-navigation-by-user-activation") && !has("allow-top-navigation"))
        flags |= sandboxing::top_navigation_by_user_activation;
    if (!has("allow-same-origin"))
        flags |= sandboxing::origin;
    if (!has("allow-forms"))
        flags |= sandboxing::forms;
    if (!has("allow-pointer-lock"))
        flags |= sandboxing::pointer_lock;
    if (!has("allow-scripts"))
        flags |= sandboxing::scripts | sandboxing::automatic_features;
    if (!has("allow-popups-to-escape-sandbox"))
        flags |= sandboxing::propagates_to_auxiliary;
    if (!has("allow-modals"))
        flags |= sandboxing::modals;
    if (!has("allow-orientation-lock"))
        flags |= sandboxing::orientation_lock;
    if (!has("allow-presentation"))
        flags |= sandboxing::presentation;
    if (!has("allow-downloads"))
        flags |= sandboxing::downloads;
    if (!has("allow-top-navigation-to-custom-protocols") && !has("allow-popups") && !has("allow-top-navigation"))
        flags |= sandboxing::custom_protocols_navigation;
    return flags;
}

std::optional<dom::Node*> this_node(js::Interpreter& interpreter, js::Value const& this_value)
{
    NodeWrapper* wrapper = internals_of(interpreter).wrapper_of(this_value);
    if (!wrapper)
        return interpreter.throw_type_error("Illegal invocation");
    return &wrapper->node();
}

std::optional<dom::Element*> this_element(js::Interpreter& interpreter, js::Value const& this_value)
{
    std::optional<dom::Node*> const node = this_node(interpreter, this_value);
    if (!node)
        return std::nullopt;
    if (!(*node)->is_element())
        return interpreter.throw_type_error("Illegal invocation");
    return static_cast<dom::Element*>(*node);
}

std::optional<dom::Document*> this_document(js::Interpreter& interpreter, js::Value const& this_value)
{
    std::optional<dom::Node*> const node = this_node(interpreter, this_value);
    if (!node)
        return std::nullopt;
    if ((*node)->type() != dom::NodeType::Document)
        return interpreter.throw_type_error("Illegal invocation");
    return static_cast<dom::Document*>(*node);
}

js::Value node_list(Realm::Internals& in, std::vector<dom::Node*> const& nodes)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::Roots const roots(interpreter);
    js::ArrayObject* list = interpreter.new_array();
    interpreter.root(js::Value::object(list));
    list->set_prototype(in.prototype("NodeList"));
    for (dom::Node* node : nodes)
        list->push(js::Value::object(in.wrap(*node)));
    return js::Value::object(list);
}

namespace {

// An interface object called as a function, which none may be: the error
// names the interface, which is the key the constructor was defined as.
Native interface_called(js::Interpreter& interpreter, js::Value const&, Args)
{
    js::NativeFunction const* const constructor = interpreter.active_native();
    std::string const name = constructor != nullptr ? member_name(*constructor) : std::string();
    return interpreter.throw_type_error("Failed to construct '" + name + "': Please use the 'new' operator");
}

// An interface nothing constructs with `new`.
Native illegal_constructor(js::Interpreter& interpreter, Args, js::Object*)
{
    return interpreter.throw_type_error("Illegal constructor");
}

// The constructor and the prototype tied to each other and to the global,
// and the prototype known to the realm by the interface's name.
js::Object* finish_interface(Realm::Internals& in, std::string_view name, js::Object& prototype, js::NativeFunction& constructor)
{
    js::Interpreter& interpreter = in.interpreter;
    constructor.take_prototype_from_new_target();
    // The interface object inherits from its parent interface's (WebIDL
    // §3.7.1): Object.getPrototypeOf(HTMLDivElement) is HTMLElement. An
    // interface with none keeps %Function.prototype%, and so does one whose
    // prototype inherits from a built-in rather than an interface — NodeList's
    // from Array.prototype, where Array as its parent would hand NodeList
    // Array's @@species. An interface prototype is known by the
    // @@toStringTag put on it below.
    js::Object* const parent = prototype.prototype();
    if (parent && parent != interpreter.intrinsics().object_prototype
        && parent->find_own(js::PropertyKey::symbol(interpreter.atoms().symbol_to_string_tag))) {
        js::PropertyRef const inherited = parent->find_own(interpreter.key("constructor"));
        if (inherited && !inherited->getter && inherited->value.is_object() && inherited->value.as_object()->is_callable())
            constructor.set_prototype(inherited->value.as_object());
    }
    constructor.put(interpreter.key("prototype"), js::Value::object(&prototype), js::frozen_attributes);
    prototype.put(interpreter.key("constructor"), js::Value::object(&constructor), js::builtin_attributes);
    prototype.put(js::PropertyKey::symbol(interpreter.atoms().symbol_to_string_tag), in.string(name), js::Configurable);
    interpreter.global()->put(interpreter.key(name), js::Value::object(&constructor), js::builtin_attributes);
    in.prototypes[std::string(name)] = &prototype;
    return &prototype;
}

}

js::Object* new_interface_prototype(Realm::Internals& in, js::Object* parent_prototype)
{
    // A dictionary from the start, which a prototype is (js/Shape.h):
    // the members it is about to be given are its alone.
    js::Object* const prototype = in.interpreter.new_object(parent_prototype);
    prototype->become_dictionary();
    return prototype;
}

js::Object* define_interface(Realm::Internals& in, std::string_view name, js::Object* parent_prototype)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    return define_plain_interface(in, name, *new_interface_prototype(in, parent_prototype), illegal_constructor, 0);
}

js::Object* define_interface(Realm::Internals& in, std::string_view name, js::Object* parent_prototype,
    js::NativeFunction::ConstructCallback construct, int length)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    return define_interface_with(in, name, *new_interface_prototype(in, parent_prototype), std::move(construct), length);
}

js::Object* define_interface_with(Realm::Internals& in, std::string_view name, js::Object& prototype)
{
    return define_plain_interface(in, name, prototype, illegal_constructor, 0);
}

js::Object* define_plain_interface(Realm::Internals& in, std::string_view name, js::Object& prototype,
    js::NativeFunction::ConstructEntry construct, int length)
{
    // The constructor from a description: no closure of its own, its name
    // read off the key it is defined as.
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::NativeSpec spec;
    spec.call = interface_called;
    spec.construct = construct;
    spec.length = static_cast<std::uint8_t>(length);
    js::NativeFunction* const constructor = interpreter.new_native(js::NativeSpec::intern(spec), interpreter.key(name));
    return finish_interface(in, name, prototype, *constructor);
}

js::Object* define_interface_with(Realm::Internals& in, std::string_view name, js::Object& prototype,
    js::NativeFunction::ConstructCallback construct, int length)
{
    if (!construct)
        return define_plain_interface(in, name, prototype, illegal_constructor, length);
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    std::string const interface_name(name);
    js::NativeFunction* constructor = interpreter.new_native(name, length,
        [interface_name](js::Interpreter& interp, js::Value const&, Args) -> Native {
            return interp.throw_type_error("Failed to construct '" + interface_name + "': Please use the 'new' operator");
        },
        std::move(construct));
    return finish_interface(in, name, prototype, *constructor);
}

void define_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, js::NativeFunction::Callback getter,
    js::NativeFunction::Callback setter, MemberKind kind)
{
    define_attribute(in.interpreter, prototype, name, std::move(getter), std::move(setter), kind);
}

void define_promise_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, js::NativeFunction::Callback getter)
{
    define_attribute(in.interpreter, prototype, name, std::move(getter), {}, MemberKind::ReturnsPromise);
}

namespace {

// A global interface (WebIDL [Global]: Window, the worker scopes): its
// members are reached through the global object by any receiver, so they
// are not checked.
bool is_global_interface(std::string_view name)
{
    return name == "Window" || name.ends_with("GlobalScope");
}

// Whether a receiver implements an interface (WebIDL §3.7.6, §3.7.7): an
// object with the interface's prototype above it on its chain. The chain
// starts above the object, so a prototype is not an instance of its own
// interface, and a plain object is an instance of nothing. An object of
// another realm has that realm's prototype for the interface, known by its
// name tag. A window's proxy stands for its window; any other proxy is no
// platform object.
// The interface's name is asked of the prototype only when the chain does
// not hold the prototype itself (a receiver of another realm).
bool receiver_implements(js::Interpreter& interpreter, js::Value const& this_value, js::Object const* prototype)
{
    if (!this_value.is_object())
        return false;
    js::Object const* object = this_value.as_object();
    if (object->is_proxy()) {
        CrossOriginObject const* const stands_for = dynamic_cast<CrossOriginObject const*>(object);
        if (stands_for == nullptr || stands_for->target() == nullptr)
            return false;
        object = stands_for->target();
    }
    for (js::Object const* p = object->prototype(); p != nullptr; p = p->prototype()) {
        if (p == prototype)
            return true;
    }
    std::string const name = interface_name_of(interpreter, *prototype);
    for (js::Object const* p = object->prototype(); p != nullptr; p = p->prototype()) {
        if (interface_name_of(interpreter, *p) == name)
            return true;
    }
    return false;
}

// The receiver an interface's member works on: `this` when it implements
// the interface; the global object for a `this` of undefined or null (a
// call with no receiver) when the global implements it; else nothing, and
// the member throws "Illegal invocation", as the browsers put it.
std::optional<js::Value> interface_receiver(js::Interpreter& interpreter, js::Value const& this_value, js::Object const* prototype)
{
    if (receiver_implements(interpreter, this_value, prototype))
        return this_value;
    if (this_value.is_nullish()) {
        // The global as scripts hold it: the window's proxy, which stands
        // for the window (and is what an event's target then is).
        js::Object* const global_this = interpreter.current_realm()->global_this;
        js::Value const global = js::Value::object(global_this != nullptr ? global_this : interpreter.global());
        if (receiver_implements(interpreter, global, prototype))
            return global;
    }
    return std::nullopt;
}

}

namespace {

// The refusal of a receiver, as the member's kind has it (MemberKind).
Native refuse_receiver(js::Interpreter& interpreter, MemberKind kind, std::string const& message)
{
    if (kind == MemberKind::LenientThis)
        return js::Value::undefined();
    if (kind == MemberKind::ReturnsPromise)
        return rejected_promise(interpreter, js::Value::object(interpreter.new_error(js::ErrorType::TypeError, message)));
    return interpreter.throw_type_error(message);
}

}

std::string interface_name_of(js::Interpreter& interpreter, js::Object const& target)
{
    std::optional<js::PropertyDescriptor> const tag
        = target.get_own_property(js::PropertyKey::symbol(interpreter.atoms().symbol_to_string_tag));
    if (tag && tag->value && tag->value->is_string())
        return tag->value->as_string()->to_utf8();
    return {};
}

namespace {

std::string too_few_arguments_message(std::string_view operation, std::string_view on, std::size_t required, std::size_t given)
{
    return "Failed to execute '" + std::string(operation) + "'" + (on.empty() ? std::string() : " on '" + std::string(on) + "'") + ": "
        + std::to_string(required) + (required == 1 ? " argument" : " arguments") + " required, but only " + std::to_string(given) + " present.";
}

}

Native too_few_arguments(js::Interpreter& interpreter, std::string_view operation, std::string_view on, std::size_t required, std::size_t given)
{
    return interpreter.throw_type_error(too_few_arguments_message(operation, on, required, given));
}

// --- Members as descriptions ---------------------------------------------------------
//
// A member is defined as a description of its function (js::NativeSpec) and
// the function is made when a script first asks for it. What a member
// checks before it runs — its receiver, its argument count, how it refuses
// — is said by the description's flags and done by the one guard below,
// where each member once held closures of its own for it.

namespace {

std::uint16_t flags_of(MemberKind kind)
{
    return kind == MemberKind::ReturnsPromise ? member_flag::returns_promise : kind == MemberKind::LenientThis ? member_flag::lenient_this : 0;
}

MemberKind kind_of(std::uint16_t flags)
{
    if ((flags & member_flag::returns_promise) != 0)
        return MemberKind::ReturnsPromise;
    return (flags & member_flag::lenient_this) != 0 ? MemberKind::LenientThis : MemberKind::Plain;
}

// What a described member's guard worked out at the function's first call.
constexpr std::uint8_t guard_unknown = 0;
constexpr std::uint8_t guard_checks_receiver = 1;
constexpr std::uint8_t guard_takes_any_receiver = 2;

// An attribute's function: a plain one's description, or a closure's, kept
// in the realm's table and described by its place there. Null for none.
js::NativeSpec const* attribute_spec(js::NativeFunction::Entry entry, std::uint16_t flags, int length, std::uint32_t datum)
{
    if (entry == nullptr)
        return nullptr;
    js::NativeSpec spec;
    spec.call = entry;
    spec.guard = member_guard;
    spec.datum = datum;
    spec.flags = flags;
    spec.length = static_cast<std::uint8_t>(length);
    return &js::NativeSpec::intern(spec);
}

js::NativeSpec const* attribute_spec(js::Interpreter& interpreter, js::NativeFunction::Callback callback, std::uint16_t flags, int length)
{
    if (!callback)
        return nullptr;
    return attribute_spec(js::closure_native, flags, length, js::keep_native_closure(interpreter, std::move(callback)));
}

}

std::string member_name(js::NativeFunction const& function)
{
    js::PropertyKey const& key = function.key();
    return key.is_atom() ? key.as_atom()->to_utf8() : std::string();
}

Native member_guard(js::Interpreter& interpreter, js::NativeFunction& function, js::Value const& this_value, Args args)
{
    js::NativeSpec const& spec = *function.spec();
    MemberKind const kind = kind_of(spec.flags);
    js::Object const* const home = function.home();
    // A member on an interface's prototype answers only for a receiver that
    // implements the interface (WebIDL §3.7.6, §3.7.7); the prototype is
    // known by its name tag, which only define_interface_with puts. One put
    // on the global object, on a global interface's prototype or on an
    // instance takes whatever it is called on.
    if (function.guard_note == guard_unknown) {
        std::string const on = home != nullptr ? interface_name_of(interpreter, *home) : std::string();
        function.guard_note = !on.empty() && !is_global_interface(on) ? guard_checks_receiver : guard_takes_any_receiver;
    }
    js::Value receiver = this_value;
    if (function.guard_note == guard_checks_receiver) {
        std::optional<js::Value> const found = interface_receiver(interpreter, this_value, home);
        if (!found) {
            // As the browsers say it: "Failed to execute 'name' on
            // 'Interface': Illegal invocation" for an operation (the short
            // form for EventTarget's, as Chromium has it), the short form
            // for an attribute unless its type is a Promise.
            std::string const on = interface_name_of(interpreter, *home);
            std::string message = "Illegal invocation";
            if (function.role() == js::NativeFunction::Role::Method) {
                if (on != "EventTarget")
                    message = "Failed to execute '" + member_name(function) + "' on '" + on + "': Illegal invocation";
            } else if (function.role() == js::NativeFunction::Role::Getter && kind == MemberKind::ReturnsPromise) {
                message = "Failed to read the '" + member_name(function) + "' property from '" + on + "': Illegal invocation";
            }
            return refuse_receiver(interpreter, kind, message);
        }
        receiver = *found;
    }
    // Called with fewer arguments than it requires — its length is how many
    // that is — an operation refuses before it looks at them (WebIDL §3.7.7,
    // the overload resolution's first step).
    if ((spec.flags & member_flag::counts_arguments) != 0 && args.size() < spec.length) {
        std::string const on = home != nullptr ? interface_name_of(interpreter, *home) : std::string();
        return refuse_receiver(interpreter, kind, too_few_arguments_message(member_name(function), on, spec.length, args.size()));
    }
    Native result = spec.call(interpreter, receiver, args);
    // What a member that returns a promise throws is that promise's rejection
    // (WebIDL §3.7.7), but for a script being ended.
    if (!result && kind == MemberKind::ReturnsPromise && interpreter.has_exception() && !interpreter.terminated())
        return rejected_promise(interpreter, interpreter.take_exception());
    return result;
}

// An accessor pair: an IDL attribute, enumerable and configurable (WebIDL
// §3.7.6), which reads and writes the object it is called on, in that
// object's realm.
void define_plain_attribute(js::Interpreter& interpreter, js::Object& target, std::string_view name, js::NativeFunction::Entry getter,
    js::NativeFunction::Entry setter, MemberKind kind, std::uint32_t datum)
{
    std::uint16_t const flags = static_cast<std::uint16_t>(js::NativeSpec::ReceiversRealm | flags_of(kind));
    target.put_lazy_accessor(interpreter.key(name), attribute_spec(getter, flags, 0, datum), attribute_spec(setter, flags, 1, datum),
        *interpreter.current_realm(), js::Enumerable | js::Configurable);
}

void define_attribute(js::Interpreter& interpreter, js::Object& target, std::string_view name, js::NativeFunction::Callback getter,
    js::NativeFunction::Callback setter, MemberKind kind)
{
    std::uint16_t const flags = static_cast<std::uint16_t>(js::NativeSpec::ReceiversRealm | flags_of(kind));
    js::NativeSpec const* const get = attribute_spec(interpreter, std::move(getter), flags, 0);
    js::NativeSpec const* const set = attribute_spec(interpreter, std::move(setter), flags, 1);
    target.put_lazy_accessor(interpreter.key(name), get, set, *interpreter.current_realm(), js::Enumerable | js::Configurable);
}

namespace {

// An operation: writable, enumerable and configurable (WebIDL §3.7.7).
js::DefinedMethod define_described_operation(js::Interpreter& interpreter, js::Object& target, std::string_view name, int length,
    js::NativeFunction::Entry entry, bool count_arguments, MemberKind kind, std::uint32_t datum)
{
    js::NativeSpec spec;
    spec.call = entry;
    spec.guard = member_guard;
    spec.datum = datum;
    spec.length = static_cast<std::uint8_t>(length);
    spec.flags = static_cast<std::uint16_t>(
        js::NativeSpec::ReceiversRealm | flags_of(kind) | (count_arguments && length > 0 ? member_flag::counts_arguments : 0));
    js::PropertyKey const key = interpreter.key(name);
    target.put_lazy(key, js::NativeSpec::intern(spec), *interpreter.current_realm(), js::Writable | js::Enumerable | js::Configurable);
    return js::DefinedMethod(target, key);
}

}

js::DefinedMethod define_plain_operation(js::Interpreter& interpreter, js::Object& target, std::string_view name, int length,
    js::NativeFunction::Entry callback, bool count_arguments, MemberKind kind, std::uint32_t datum)
{
    return define_described_operation(interpreter, target, name, length, callback, count_arguments, kind, datum);
}

js::DefinedMethod define_operation(js::Interpreter& interpreter, js::Object& target, std::string_view name, int length,
    js::NativeFunction::Callback callback, bool count_arguments, MemberKind kind)
{
    return define_described_operation(interpreter, target, name, length, js::closure_native, count_arguments, kind,
        js::keep_native_closure(interpreter, std::move(callback)));
}

js::DefinedMethod define_promise_operation(js::Interpreter& interpreter, js::Object& target, std::string_view name, int length,
    js::NativeFunction::Callback callback, bool count_arguments)
{
    return define_operation(interpreter, target, name, length, std::move(callback), count_arguments, MemberKind::ReturnsPromise);
}

// The reflected-attribute helpers themselves are in Reflect.cpp.

// --- The internals ----------------------------------------------------------------

Realm::Internals::Internals(Realm& the_realm, dom::Document& the_document, net::Url the_url, HostHooks the_hooks)
    : realm(the_realm)
    , document(&the_document)
    , url(std::move(the_url))
    , hooks(std::move(the_hooks))
    , own_agent(std::make_unique<Agent>())
    , agent(*own_agent)
    , interpreter(agent.interpreter)
    , realm_record(interpreter.current_realm())
    , origin_url(url)
    , referrer(hooks.referrer)
{
    give_document_states();
}

Realm::Internals::Internals(Realm& the_realm, Agent& the_agent, dom::Document& the_document, net::Url the_url, HostHooks the_hooks)
    : realm(the_realm)
    , document(&the_document)
    , url(std::move(the_url))
    , hooks(std::move(the_hooks))
    , agent(the_agent)
    , interpreter(the_agent.interpreter)
    , realm_record(the_agent.interpreter.create_realm())
    , origin_url(url)
{
    give_document_states();
}

void Realm::Internals::give_document_states()
{
    // What the selectors read of the controls: the live checkedness and
    // value the host or this realm keeps. The document may outlive the
    // realm, so each answer first asks whether the realm is still here.
    std::weak_ptr<bool> const here = alive;
    Internals* const self = this;
    document->live_checked = [here, self](dom::Element const& element) -> std::optional<bool> {
        if (here.expired())
            return std::nullopt;
        // An option's, and a select's, only as far as one was chosen
        // (dom::forms::LiveChoice).
        if (element.is_html("option") || element.is_html("select"))
            return dirty_checked_of(*self, element);
        return control_checked_of(*self, element);
    };
    document->live_value = [here, self](dom::Element const& element) -> std::optional<std::string> {
        if (here.expired())
            return std::nullopt;
        // (A file input has a value when it has a file.)
        if (element.is_html("input") && dom::forms::input_type(element) == "file") {
            auto const chosen = chosen_files_of(*self, element).first;
            return chosen.empty() ? std::string() : chosen.front().name;
        }
        return control_value_of(*self, element);
    };
    // A pattern attribute (§4.10.5.3.6): ^(?:pattern)$ as a JavaScript
    // regular expression — under u rather than the v the standard now names,
    // which the engine's regular expressions do not have yet. No realm is
    // needed: the regular expressions are the engine's own, without a heap.
    document->pattern_matches = [](std::string_view pattern, std::string_view value) -> std::optional<bool> {
        js::RegexFlags flags;
        flags.unicode_sets = true;
        // The pattern must compile on its own first: one that closes the
        // group around it (")|(") is no pattern at all.
        if (!js::Regex::compile(js::utf16_from_utf8(pattern), flags))
            return std::nullopt;
        std::optional<js::Regex> const compiled = js::Regex::compile(u"^(?:" + js::utf16_from_utf8(pattern) + u")$", flags);
        if (!compiled)
            return std::nullopt;
        return compiled->exec(js::utf16_from_utf8(value), 0).has_value();
    };
    // A slot whose assigned nodes changed is told when the mutation
    // observers are next notified (DOM §4.2.2.5).
    document->on_slot_signal = [here, self] {
        if (!here.expired())
            slot_change_signalled(*self);
    };
    // The document's animations, whoever makes them first (a style's
    // animation-name, a script): the realm gives them its clock and runs
    // their frames.
    document->on_animations_made = [here, self] {
        if (!here.expired())
            animations_made(*self);
    };
    if (document->animations)
        animations_made(*this);
    // And its SMIL animations, from the first animation element made.
    document->on_smil_element_made = [here, self] {
        if (!here.expired())
            smil_timeline(*self, true);
    };
    if (document->has_smil_elements)
        smil_timeline(*this, true);
}

js::Object* Realm::Internals::prototype(std::string_view name) const
{
    auto const it = prototypes.find(std::string(name));
    if (it != prototypes.end())
        return it->second;
    // One of a group of interfaces the realm put off is made by asking.
    return interface_groups.empty() ? nullptr : deferred_prototype(name);
}

double coarse_clock_ms()
{
    using namespace std::chrono;
    auto const us = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    return static_cast<double>(us - us % 100) / 1000.0;
}

double Realm::Internals::now() const
{
    if (hooks.now)
        return hooks.now();
    return coarse_clock_ms();
}

void Realm::Internals::console(std::string_view level, std::string_view message) const
{
    if (hooks.console)
        hooks.console(level, message);
}

void Realm::Internals::trace(std::string_view message) const
{
    if (hooks.trace)
        hooks.trace(message);
}

// --- The document's Content Security Policy ----------------------------------------------

void adopt_meta_policies(net::ContentSecurityPolicy& policy, dom::Document const& document)
{
    // HTML §4.2.5.3: a <meta http-equiv=content-security-policy> that is a
    // child of the head, with a content attribute, enforces its policy.
    for (dom::Node const* child : document.children()) {
        if (!child->is_element() || !static_cast<dom::Element const*>(child)->is_html("html"))
            continue;
        for (dom::Node const* html_child : child->children()) {
            if (!html_child->is_element() || !static_cast<dom::Element const*>(html_child)->is_html("head"))
                continue;
            for (dom::Node const* head_child : html_child->children()) {
                if (!head_child->is_element())
                    continue;
                auto const& meta = *static_cast<dom::Element const*>(head_child);
                if (!meta.is_html("meta"))
                    continue;
                dom::Attr const* const equiv = meta.find_attribute("http-equiv");
                dom::Attr const* const content = meta.find_attribute("content");
                if (equiv && content && ascii_ci_equals(equiv->value, "content-security-policy"))
                    policy.add_meta(content->value);
            }
        }
    }
}

void Realm::Internals::adopt_meta_policies()
{
    if (hooks.policy)
        bindings::adopt_meta_policies(*hooks.policy, *document);
}

net::RequestGuard Realm::Internals::request_guard(net::ResourceKind kind, std::string nonce, bool parser_inserted)
{
    net::RequestGuard guard;
    if (hooks.policy) {
        adopt_meta_policies();
        guard = hooks.policy->guard(kind, std::move(nonce), parser_inserted);
    }
    // The document asking: its own address, or for one without a web
    // address of its own (about:blank, srcdoc, a blob) the one its origin
    // came from. An extension's page is asked for by its address too: in a
    // sandboxed frame its origin is no one's, and its files are still its
    // extension's to load.
    net::Url const& own = realm.url();
    bool const has_own = own.scheme == "http" || own.scheme == "https" || own.scheme == "chrome-extension" || own.scheme == "moz-extension";
    guard.client = has_own ? own : origin_url;
    guard.client_opaque = realm.origin_text() == "null";
    return guard;
}

bool Realm::Internals::inline_refused(net::InlineKind kind, std::string_view nonce, std::string_view source)
{
    if (!hooks.policy)
        return false;
    adopt_meta_policies();
    return hooks.policy->inline_refusal(kind, nonce, source).has_value();
}

std::optional<std::string> Realm::Internals::compile_strings_refusal()
{
    if (!hooks.policy)
        return hooks.world_policy ? hooks.world_policy->eval_refusal() : std::nullopt;
    adopt_meta_policies();
    return hooks.policy->eval_refusal();
}

std::optional<std::string> Realm::Internals::compile_wasm_refusal()
{
    if (!hooks.policy)
        return hooks.world_policy ? hooks.world_policy->wasm_refusal() : std::nullopt;
    adopt_meta_policies();
    return hooks.policy->wasm_refusal();
}

bool Realm::Internals::scripts_sandboxed() const
{
    return (sandbox_flags & sandboxing::scripts) != 0 || (hooks.policy != nullptr && !hooks.policy->sandbox_allows_scripts());
}

net::Url const& Realm::Internals::fallback_base_url() const
{
    if (auxiliary && url.scheme == "about" && url.serialize_path() == "blank")
        return auxiliary->creator_base;
    if (parent_realm != nullptr && url.scheme == "about") {
        std::string const address = url.serialize(true);
        if (address == "about:srcdoc" || address == "about:blank")
            return parent_realm->base_url();
    }
    return url;
}

net::Url const& Realm::Internals::base_url() const
{
    net::Url const& fallback = fallback_base_url();
    // A document that was never given a base element — nearly every one —
    // is asked nothing more than that.
    if (document == nullptr)
        return fallback;
    if (!document->may_have_base()) {
        TextEncoding const encoding = html::query_encoding_of(*document);
        if (fallback.query_encoding == encoding)
            return fallback;
        base_url_encoded = fallback;
        base_url_encoded->query_encoding = encoding;
        return *base_url_encoded;
    }
    if (!base_url_kept || base_url_kept_at != mutations || base_url_kept_bases != document->base_elements_made()) {
        base_url_kept = html::document_base_url(*document, fallback);
        base_url_kept_at = mutations;
        base_url_kept_bases = document->base_elements_made();
    }
    return *base_url_kept;
}

net::Url Realm::Internals::base_url_for(dom::Element const& element) const
{
    net::Url base = base_url();
    base.query_encoding = html::query_encoding_of(element.document());
    return base;
}

void Realm::Internals::report_uncaught(js::Value const& thrown, std::string_view where)
{
    ++stats.uncaught_errors;
    std::string const message = "Uncaught " + interpreter.describe(thrown);
    // "Report an exception" (HTML §8.1.4.3): an ErrorEvent named error at the
    // global object — the window, or a worker's scope — whose onerror handler
    // takes the event's five parts and cancels it by answering true. What is
    // thrown while one is being reported is said on the console alone.
    if (!reporting_exception && !ended) {
        reporting_exception = true;
        js::Interpreter::Roots const roots(interpreter);
        interpreter.root(thrown);
        EventObject* const event = new_event("ErrorEvent", "error", false, true);
        interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        event->message = message;
        // An inline script's file is its document: the console's "(inline)"
        // is not part of the address.
        std::string_view file = where;
        if (file.ends_with(" (inline)"))
            file.remove_suffix(9);
        event->filename = std::string(file);
        event->detail_value = thrown;
        bool const handled = !dispatch(*event, window_proxy());
        reporting_exception = false;
        if (handled)
            return;
    }
    // A worker's goes on to the document that started it, whose Worker is
    // told, and whose console says it when nothing there deals with it.
    if (worker != nullptr) {
        worker_report_error(*this, message, where);
        return;
    }
    console("error", message + (where.empty() ? std::string() : " (" + std::string(where) + ")") + interpreter.stack_lines_for_console(thrown));
}

Realm::Internals::Entry::Entry(Internals& the_internals)
    : host_entry(the_internals.agent)
    , internals(the_internals)
    , outer(std::exchange(the_internals.agent.entry_realm, &the_internals))
    , started(the_internals.now())
    , realm_scope(the_internals.interpreter, the_internals.realm_record)
{
    ++internals.agent.script_depth;
    ++internals.agent.account_depth;
    // Time is measured on the steady clock even when timers run on a
    // virtual one: this is a cost, not a schedule.
    using namespace std::chrono;
    started = static_cast<double>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count()) / 1000.0;
}

Realm::Internals::Entry::~Entry()
{
    internals.agent.entry_realm = outer;
    // The account is written at the end, by the outermost entry alone: an
    // entry nested in it — a listener the script dispatched to, a custom
    // element it made — is in its span already, and so are the microtasks
    // that run on the way out. What the stats say the engine took is then
    // never more than the wall clock saw.
    struct Account {
        Entry const& entry;
        ~Account()
        {
            if (--entry.internals.agent.account_depth != 0)
                return;
            using namespace std::chrono;
            double const finished = static_cast<double>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count()) / 1000.0;
            entry.internals.stats.script_ms += finished - entry.started;
        }
    } const account { *this };
    if (--internals.agent.script_depth == 0) {
        internals.realm.perform_microtask_checkpoint();
        // What waits for the script and its microtasks to be over.
        while (!internals.agent.after_script.empty()) {
            std::vector<std::function<void()>> due = std::move(internals.agent.after_script);
            internals.agent.after_script.clear();
            for (std::function<void()>& step : due)
                step();
        }
        // A run of script has ended: what its natives grew — an array
        // filled in one call — is there for the heap to see.
        internals.interpreter.heap().note_entry();
    }
    // A heap over its ceiling has ended the script that was running and
    // runs no other: said once for the page, where every entry ends.
    if (internals.interpreter.out_of_memory() && !internals.agent.said_out_of_memory) {
        internals.agent.said_out_of_memory = true;
        std::size_t const megabytes = internals.interpreter.heap().limit() / (1024u * 1024u);
        internals.console("error",
            "out of memory: the page's scripts were stopped, its heap over " + std::to_string(megabytes) + " MB");
        // The host tells the reader. A frame's realm has the page's heap
        // and its own hooks: the page's are the ones a host gave.
        Internals* page = &internals;
        while (page->parent_realm)
            page = page->parent_realm;
        if (page->hooks.out_of_memory)
            page->hooks.out_of_memory();
    }
}

void Realm::Internals::call_reporting(js::Value const& callee, js::Value const& this_value, Args arguments, std::string_view where)
{
    Entry const entry(*this);
    enter_callback(callee);
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(callee);
    interpreter.root(this_value);
    for (js::Value const& argument : arguments)
        interpreter.root(argument);
    js::Outcome const outcome = interpreter.call_outcome(callee, this_value, arguments);
    if (!outcome.ok) {
        if (interpreter.terminated())
            return; // the host stopped the script; nothing to report but the count
        report_uncaught(outcome.value, where);
    }
}

js::RealmRecord* associated_realm(js::Interpreter& interpreter, js::Object& object)
{
    js::RealmRecord* const current = interpreter.current_realm();
    js::Object* from = &object;
    while (from->class_id() == js::Object::Class::BoundFunction)
        from = static_cast<js::BoundFunction const&>(*from).target();
    if (from->is_proxy()) {
        js::RealmRecord* const made_in = static_cast<js::ProxyObject const&>(*from).made_in();
        return made_in != nullptr ? made_in : current;
    }
    if (from->is_callable()) {
        js::RealmRecord* const own = static_cast<js::Function const&>(*from).realm();
        return own != nullptr ? own : current;
    }
    for (js::Object* at = from; at != nullptr && !at->is_proxy(); at = at->prototype()) {
        if (js::RealmRecord* const home = at->home_realm())
            return home;
        js::PropertyRef const found = at == from ? js::PropertyRef() : at->peek_own(interpreter.key("constructor"));
        if (found == nullptr || found->accessor || found->lazy != js::Property::NotLazy || !js::Interpreter::is_callable(found->value))
            continue;
        if (js::Object* const constructor = found->value.as_object(); !constructor->is_proxy()) {
            if (js::RealmRecord* const own = static_cast<js::Function const&>(*constructor).realm())
                return own;
        }
    }
    return current;
}

Native call_callback_interface(js::Interpreter& interpreter, js::Value const& callback, std::string_view operation,
    js::Value const& this_value, Args arguments)
{
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(callback);
    js::Interpreter::RealmScope const inside(interpreter, associated_realm(interpreter, *callback.as_object()));
    if (js::Interpreter::is_callable(callback))
        return interpreter.call(callback, this_value, arguments);
    std::optional<js::Value> const method = interpreter.get(callback, operation);
    if (!method)
        return std::nullopt;
    if (!js::Interpreter::is_callable(*method))
        return interpreter.throw_type_error("The callback's " + std::string(operation) + " is not a function.");
    interpreter.root(*method);
    return interpreter.call(*method, callback, arguments);
}

void Realm::Internals::enter_callback(js::Value const& callback)
{
    if (!callback.is_object())
        return;
    if (js::RealmRecord* const of = associated_realm(interpreter, *callback.as_object()); of != nullptr && of->host_defined != nullptr)
        agent.entry_realm = &static_cast<Realm*>(of->host_defined)->internals();
}

void Realm::Internals::call_interface_reporting(js::Value const& callback, std::string_view operation, js::Value const& this_value,
    Args arguments, std::string_view where)
{
    Entry const entry(*this);
    enter_callback(callback);
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(callback);
    interpreter.root(this_value);
    for (js::Value const& argument : arguments)
        interpreter.root(argument);
    if (call_callback_interface(interpreter, callback, operation, this_value, arguments) || interpreter.terminated())
        return;
    js::Value const thrown = interpreter.root(interpreter.take_exception());
    report_in_realm_of(callback, thrown, where);
}

void Realm::Internals::report_in_realm_of(js::Value const& object, js::Value const& thrown, std::string_view where)
{
    js::RealmRecord* const realm_from = associated_realm(interpreter, *object.as_object());
    auto* const host = static_cast<Realm*>(realm_from->host_defined);
    if (host == nullptr) {
        report_uncaught(thrown, where);
        return;
    }
    js::Interpreter::RealmScope const inside(interpreter, realm_from);
    host->internals().report_uncaught(thrown, where);
}

std::optional<std::string> Realm::Internals::to_utf8(js::Value const& value)
{
    std::optional<js::JsString*> const text = interpreter.to_string(value);
    if (!text)
        return std::nullopt;
    return (*text)->to_utf8();
}

Native Realm::Internals::throw_dom_exception(std::string_view name, std::string_view message)
{
    return interpreter.throw_value(make_dom_exception(name, message));
}

// A DOMException as a value: what throw_dom_exception raises, and what a
// page gets from `new DOMException` or a rejected promise — built without
// passing through the interpreter's throw, which counts and traces.
js::Value Realm::Internals::make_dom_exception(std::string_view name, std::string_view message)
{
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* error = interpreter.new_error(js::ErrorType::Error, message);
    if (js::Object* proto = prototype("DOMException"))
        error->set_prototype(proto);
    error->put(interpreter.key("name"), string(name), js::builtin_attributes);
    static constexpr std::pair<std::string_view, int> codes[] = {
        { "IndexSizeError", 1 }, { "HierarchyRequestError", 3 }, { "WrongDocumentError", 4 },
        { "InvalidCharacterError", 5 }, { "NoModificationAllowedError", 7 }, { "NotFoundError", 8 },
        { "NotSupportedError", 9 }, { "InUseAttributeError", 10 }, { "InvalidStateError", 11 }, { "SyntaxError", 12 },
        { "InvalidModificationError", 13 }, { "NamespaceError", 14 }, { "InvalidAccessError", 15 },
        { "TypeMismatchError", 17 }, { "SecurityError", 18 }, { "NetworkError", 19 }, { "AbortError", 20 },
        { "URLMismatchError", 21 }, { "QuotaExceededError", 22 }, { "TimeoutError", 23 },
        { "InvalidNodeTypeError", 24 }, { "DataCloneError", 25 }
    };
    int code = 0;
    for (auto const& [candidate, number] : codes) {
        if (candidate == name)
            code = number;
    }
    error->put(interpreter.key("code"), js::Value::number(code), js::builtin_attributes);
    return js::Value::object(error);
}

// --- Wrappers -----------------------------------------------------------------------

js::Object* Realm::Internals::prototype_for(dom::Node const& node) const
{
    switch (node.type()) {
    case dom::NodeType::Document: {
        // An HTML document is an HTMLDocument, an XML one an XMLDocument, and
        // one `new Document()` made a Document (DOM §4.5.1).
        auto const& wrapped = static_cast<dom::Document const&>(node);
        return prototype(wrapped.plain ? "Document" : wrapped.xml ? "XMLDocument" : "HTMLDocument");
    }
    case dom::NodeType::DocumentFragment:
        return prototype(node.is_shadow_root() ? "ShadowRoot" : "DocumentFragment");
    case dom::NodeType::Text:
        return prototype(static_cast<dom::Text const&>(node).cdata_section ? "CDATASection" : "Text");
    case dom::NodeType::Comment:
        return prototype("Comment");
    case dom::NodeType::ProcessingInstruction:
        return prototype("ProcessingInstruction");
    case dom::NodeType::DocumentType:
        return prototype("DocumentType");
    case dom::NodeType::Element: {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html()) {
            auto const it = tag_interfaces.find(element.local_name());
            if (it != tag_interfaces.end()) {
                if (js::Object* proto = prototype(it->second))
                    return proto;
            }
            return prototype("HTMLElement");
        }
        if (element.namespace_uri() == dom::ns::svg)
            return prototype(svg_interface_for(element.local_name()));
        if (element.namespace_uri() == dom::ns::mathml)
            return prototype(element.local_name() == "a" ? "MathMLAnchorElement" : "MathMLElement");
        return prototype("Element");
    }
    }
    return prototype("Node");
}

js::Object* Realm::Internals::wrap(dom::Node& node)
{
    if (world_of) {
        if (auto const kept = world_wrappers.find(&node); kept != world_wrappers.end())
            return kept->second;
    } else if (node.wrapper) {
        return node.wrapper;
    }
    js::Object* proto = prototype_for(node);
    NodeWrapper* wrapper = interpreter.heap().allocate<NodeWrapper>(proto, *realm_record, node);
    // A form answers for its controls' names (form.q), which no cache may
    // answer for from its shape.
    if (node.is_element() && static_cast<dom::Element&>(node).is_html("form")) {
        wrapper->mark_uncacheable();
        wrapper->mark_form();
    }
    // A document's location is a property of its own that nothing changes.
    if (node.type() == dom::NodeType::Document) {
        auto const getter = same_objects.find("get document.location"), setter = same_objects.find("set document.location");
        if (getter != same_objects.end() && setter != same_objects.end())
            wrapper->put_accessor(interpreter.key("location"), getter->second, setter->second, js::Enumerable);
    }
    if (world_of) {
        wrapper->set_world(world_wrappers);
        world_wrappers[&node] = wrapper;
    } else {
        node.wrapper = wrapper;
    }
    return wrapper;
}

js::Object* Realm::Internals::existing_wrapper(dom::Node& node)
{
    if (!world_of)
        return node.wrapper;
    auto const kept = world_wrappers.find(&node);
    return kept != world_wrappers.end() ? kept->second : nullptr;
}

NodeWrapper& wrapper_for(Realm::Internals& in, dom::Node& node)
{
    return *static_cast<NodeWrapper*>(in.wrap(node));
}

NodeWrapper* Realm::Internals::wrapper_of(js::Value const& value) const
{
    if (!value.is_object() || !value.as_object()->is_host())
        return nullptr;
    // Every host object is a js::Object subclass of ours; the node wrappers
    // are told apart by the cached slot pointing back at them.
    auto* wrapper = dynamic_cast<NodeWrapper*>(value.as_object());
    // A wrapper another document's realm made in this agent is accepted — a
    // frame's node reached or adopted by its page — but never a detached one.
    if (!wrapper || wrapper->detached() || &wrapper->realm().internals().agent != &agent)
        return nullptr;
    return wrapper;
}

// --- Scripts -------------------------------------------------------------------------

bool is_javascript_type(std::string_view type)
{
    static constexpr std::string_view types[] = {
        "application/ecmascript", "application/javascript", "application/x-ecmascript", "application/x-javascript",
        "text/ecmascript", "text/javascript", "text/javascript1.0", "text/javascript1.1", "text/javascript1.2",
        "text/javascript1.3", "text/javascript1.4", "text/javascript1.5", "text/jscript", "text/livescript",
        "text/x-ecmascript", "text/x-javascript"
    };
    for (std::string_view const candidate : types) {
        if (candidate == type)
            return true;
    }
    return false;
}

namespace {

std::string trimmed(std::string_view text)
{
    std::size_t start = 0;
    std::size_t end = text.size();
    while (start < end && is_html_space(text[start]))
        ++start;
    while (end > start && is_html_space(text[end - 1]))
        --end;
    return std::string(text.substr(start, end - start));
}

} // namespace

// The attribute that names a script's file: src for HTML's script; for
// SVG's (SVG 2 §6.4) href, the plain one before XLink's under any prefix.
dom::Attr const* script_source(dom::Element const& script)
{
    if (!script.is_svg("script"))
        return script.find_attribute("src");
    dom::Attr const* xlink = nullptr;
    for (dom::Attr const& attribute : script.attributes()) {
        if (attribute.local_name != "href")
            continue;
        if (attribute.namespace_uri.empty())
            return &attribute;
        if (attribute.namespace_uri == dom::ns::xlink)
            xlink = &attribute;
    }
    return xlink;
}

void Realm::Internals::run_inserted_scripts()
{
    while (!inserted_scripts.empty()) {
        std::function<void()> const next = std::move(inserted_scripts.front());
        inserted_scripts.pop_front();
        next();
    }
}

namespace {

// "Fetch a classic script", its last step: the text in the encoding a byte
// order mark says, else the Content-Type, else the element's charset, else
// the document's own.
std::string classic_script_text(FetchedScript fetched, std::string const& charset, std::string const& document_encoding)
{
    std::string_view bytes = fetched.bytes;
    std::optional<html::Encoding> encoding;
    if (bytes.starts_with("\xEF\xBB\xBF")) {
        encoding = html::Encoding::Utf8;
        bytes.remove_prefix(3);
    } else if (bytes.starts_with("\xFE\xFF") || bytes.starts_with("\xFF\xFE")) {
        encoding = bytes[0] == '\xFE' ? html::Encoding::Utf16Be : html::Encoding::Utf16Le;
        bytes.remove_prefix(2);
    }
    if (std::optional<std::string> const named = html::charset_of(fetched.content_type); !encoding && named)
        encoding = text_encoding_from_label(*named);
    if (!encoding)
        encoding = text_encoding_from_label(charset);
    if (!encoding)
        encoding = text_encoding_from_label(document_encoding);
    if (encoding.value_or(html::Encoding::Utf8) != html::Encoding::Utf8)
        return to_utf8(html::decode(bytes, *encoding));
    return bytes.size() == fetched.bytes.size() ? std::move(fetched.bytes) : std::string(bytes);
}

}

void Realm::Internals::prepare_script(dom::Element& script, bool from_parser, Internals* world)
{
    // §4.12.1.1, the parts a classic script needs.
    if (started_scripts.contains(&script))
        return;
    started_scripts.insert(&script);
    // Once the parser's own script is done and no other script is running,
    // the scripts it inserted run: they have arrived, as far as a page can
    // tell, the moment it yields.
    struct RunInserted {
        Internals& in;
        bool after;
        ~RunInserted()
        {
            if (after && in.current_script == nullptr)
                in.run_inserted_scripts();
        }
    } const run_inserted { *this, from_parser };
    // Scripting is disabled for an element whose document has no window —
    // one made by `new Document()`, createHTMLDocument, a parser or a clone:
    // a script put into it has started, and never runs.
    if (&script.document() != document)
        return;
    // Step 3 of the sandboxing: a document sandboxed without allow-scripts
    // runs none.
    if (scripts_sandboxed()) {
        ++stats.scripts_refused;
        return;
    }
    std::string type = ascii_lower(trimmed(attribute_or_empty(script, "type")));
    if (type.empty()) {
        std::string const language = ascii_lower(trimmed(attribute_or_empty(script, "language")));
        if (!language.empty() && language != "javascript" && language != "jscript" && language != "ecmascript"
            && !language.starts_with("javascript1.")) {
            ++stats.scripts_skipped;
            return;
        }
        type = "text/javascript";
    }
    if (type == "importmap") {
        register_import_map(script);
        return;
    }
    // One an extension's script put here: the policy of its world is over
    // it, whatever the page's own says.
    if (world != nullptr && world->hooks.world_policy && (type == "module" || is_javascript_type(type))) {
        net::ContentSecurityPolicy& own = *world->hooks.world_policy;
        dom::Attr const* const src = script_source(script);
        std::optional<net::Url> const named = src ? net::parse_url(src->value, &base_url()) : std::nullopt;
        std::optional<std::string> refusal;
        if (named)
            refusal = own.request_refusal(net::ResourceKind::Script, *named, false);
        else if (!src && !world->hooks.page_judges_inline_scripts)
            refusal = own.inline_refusal(net::InlineKind::Script, {}, html::text_content(script));
        if (refusal) {
            ++stats.scripts_refused;
            console("error", "A script an extension added was refused by the extension's own Content Security Policy.");
            if (src)
                post_task([this, &script] { realm.dispatch_event(&script, "error"); });
            return;
        }
    }
    if (type == "module") {
        // A module a script inserted is never run inside the insertion:
        // its graph is fetched and it runs once the inserting script is done.
        if (from_parser) {
            prepare_module_script(script, true);
        } else {
            inserted_scripts.push_back([this, &script] { prepare_module_script(script, false); });
            post_task([this] { run_inserted_scripts(); });
        }
        return;
    }
    if (!is_javascript_type(type)) {
        ++stats.scripts_skipped; // a data block: JSON, a template
        return;
    }
    std::string const nonce = attribute_or_empty(script, "nonce");
    if (dom::Attr const* src = script_source(script)) {
        // The address is settled now, against the base as it stands.
        std::optional<net::Url> const resolved = src->value.empty() ? std::nullopt : net::parse_url(src->value, &base_url());
        auto fetch_and_run = [this, &script, resolved, written = src->value, nonce, from_parser] {
            std::optional<FetchedScript> fetched;
            if (resolved && resolved->scheme == "blob") {
                // A script at a blob: URL is read out of the blob URL store,
                // under the page's policy as any other address is.
                net::RequestGuard const guard = request_guard(net::ResourceKind::Script, nonce, from_parser);
                auto const entry = blob_for(*this, resolved->serialize(true));
                if (entry && !(guard.refusal && guard.refusal(*resolved, false)))
                    fetched = FetchedScript(std::string(entry->bytes.begin(), entry->bytes.end()), entry->type);
            } else if (resolved && hooks.fetch_script) {
                net::RequestGuard guard = request_guard(net::ResourceKind::Script, nonce, from_parser);
                // (A resource policy is for what is asked for without CORS.)
                if (script.has_attribute("crossorigin"))
                    guard.response_refusal = nullptr;
                fetched = hooks.fetch_script(*resolved, guard);
            }
            if (!fetched) {
                ++stats.external_failed;
                console("error", "script " + (resolved ? resolved->serialize() : written) + " could not be loaded");
                realm.dispatch_event(&script, "error");
                return;
            }
            ++stats.external_fetched;
            std::string source = classic_script_text(std::move(*fetched), attribute_or_empty(script, "charset"), document->encoding);
            std::string name = resolved->serialize();
            bool const deferred = from_parser && (script.has_attribute("defer") || script.has_attribute("async"));
            if (deferred) {
                deferred_scripts.push_back(PendingScript { &script, std::move(source), std::move(name) });
                return;
            }
            execute_script(script, source, name);
        };
        // An external script a script inserted is fetched in parallel and
        // run when it has arrived (§4.12.1.1, steps 31 to 33): never inside
        // the insertion, so the inserting script can still give it its
        // load handler. In the order inserted, once no script is running.
        if (from_parser) {
            fetch_and_run();
        } else {
            inserted_scripts.push_back(std::move(fetch_and_run));
            post_task([this] { run_inserted_scripts(); });
        }
        return;
    }
    std::string const source = html::text_content(script);
    // §4.12.1.1 step 20: the inline check, the text as written.
    if (inline_refused(net::InlineKind::Script, nonce, source)) {
        ++stats.scripts_refused;
        return;
    }
    execute_script(script, source, url.serialize() + " (inline)");
}

void Realm::Internals::execute_script(dom::Element& script, std::string const& source, std::string const& name)
{
    dom::Element* const previous = current_script;
    current_script = &script;
    ++stats.scripts_run;
    bool const from_file = script_source(script) != nullptr;
    if (from_file)
        ++ignore_destructive_writes;
    js::Outcome const outcome = realm.run(source, name);
    if (from_file)
        --ignore_destructive_writes;
    if (!outcome.ok)
        ++stats.scripts_failed;
    current_script = previous;
    if (from_file && !interpreter.terminated())
        realm.dispatch_event(&script, "load");
}

// --- Module scripts (§4.12.1.1 for type=module; §8.1.7 for the fetch and the run) ----------

// The module map is keyed by URL. An inline module has no URL of its own,
// so its key is made unique per element, while its base — for a relative
// specifier, and for import.meta.url — stays the document's URL.
std::string Realm::Internals::inline_module_key()
{
    return url.serialize() + " (inline module " + std::to_string(++inline_modules) + ")";
}

net::Url Realm::Internals::module_base_of(std::string_view referrer_key) const
{
    if (auto const inline_base = inline_module_bases.find(std::string(referrer_key)); inline_base != inline_module_bases.end())
        return inline_base->second;
    if (std::optional<net::Url> const parsed = net::parse_url(referrer_key, nullptr))
        return *parsed;
    // A classic script's name ("…/page.html (inline)", "<test>"): the document's.
    return url;
}

// §4.12.1.1 "register an import map": the element's text, parsed against
// the document's base and merged into the document's map. A map with a src
// is not fetched; one that does not parse is an error said on the console,
// and every entry dropped on the way a warning.
void Realm::Internals::register_import_map(dom::Element& script)
{
    if (script.has_attribute("src")) {
        console("error", "an import map is written inside its element: one with a src is not fetched");
        realm.dispatch_event(&script, "error");
        return;
    }
    std::string const text = html::text_content(script);
    if (inline_refused(net::InlineKind::Script, attribute_or_empty(script, "nonce"), text)) {
        ++stats.scripts_refused;
        return;
    }
    std::string error;
    std::vector<std::string> warnings;
    std::optional<ImportMap> parsed = parse_import_map(*this, text, base_url(), error, warnings);
    if (parsed)
        merge_import_map(import_map, std::move(*parsed), warnings);
    for (std::string const& warning : warnings)
        console("warn", warning);
    if (!parsed)
        console("error", "the import map could not be read: " + error);
}

void Realm::Internals::install_module_hooks()
{
    interpreter.set_module_hooks(
        // §8.1.5.3 "resolve a module specifier": through the document's
        // import map, scopes first; then a URL, or a relative reference
        // that begins with "/", "./" or "../" against the referrer's base.
        [&agent_interpreter = interpreter](std::string_view referrer_key, std::string_view specifier, std::string& error) -> std::optional<std::string> {
            Internals const& asking = internals_of(agent_interpreter);
            std::optional<net::Url> const resolved
                = resolve_module_specifier(asking.import_map, specifier, asking.module_base_of(referrer_key), error);
            if (!resolved)
                return std::nullopt;
            return resolved->serialize();
        },
        [&agent_interpreter = interpreter](std::string_view key, std::string& error) -> std::optional<std::u16string> {
            // The realm whose module graph asks is the one running.
            Internals& asking = internals_of(agent_interpreter);
            std::optional<std::string> const source = asking.fetch_module_source(std::string(key), asking.module_credentials_include, error);
            if (!source)
                return std::nullopt;
            return js::utf16_from_utf8(*source);
        });
    // The rest of a module's level started while it is parsed (§8.1.7.2.4
    // fetches the descendants in parallel): a module of the page's own
    // origin, which goes with the page's cookies and no Origin header and so
    // is the very request the fetch above makes, and only where the page's
    // policy lets the address be asked for at all.
    interpreter.set_import_task([&agent_interpreter = interpreter](js::Value const& callback) {
        Internals& asking = internals_of(agent_interpreter);
        auto keep = std::make_shared<js::Persistent>(agent_interpreter.heap(), callback);
        asking.post_task([&asking, keep] {
            Entry const entry(asking);
            asking.interpreter.call(keep->value(), js::Value::undefined(), {});
        });
    });
    interpreter.set_module_prefetcher([&agent_interpreter = interpreter](std::string_view key) {
        Internals& asking = internals_of(agent_interpreter);
        if (!asking.hooks.prefetch_script || (asking.sandbox_flags & sandboxing::origin))
            return;
        std::optional<net::Url> target = net::parse_url(key, nullptr);
        if (!target || (target->scheme != "http" && target->scheme != "https")
            || target->serialize_origin() != asking.origin_url.serialize_origin())
            return;
        // Asked quietly: the request proper reports a refusal, once.
        if (asking.hooks.policy
            && !asking.hooks.policy->allows_quietly(net::ResourceKind::Script, *target, asking.module_nonce))
            return;
        if (asking.request_guard(net::ResourceKind::Script, asking.module_nonce, asking.module_parser_inserted)
                .upgrade_insecure)
            target = net::upgraded_insecure(*target);
        asking.hooks.prefetch_script(*target);
    });
}

// §8.1.7.2.7 "fetch a single module script": a GET in CORS mode with the
// credentials the root element asked for, whose response is a JavaScript
// type; anything else is a network error for the whole graph.
std::optional<std::string> Realm::Internals::fetch_module_source(std::string const& key, bool include_credentials, std::string& error)
{
    std::optional<net::Url> const target = net::parse_url(key, nullptr);
    if (!target) {
        error = "not a URL";
        return std::nullopt;
    }
    PageRequest request;
    request.url = *target;
    request.mode = FetchMode::Cors;
    request.credentials = include_credentials ? FetchCredentials::Include : FetchCredentials::SameOrigin;
    request.destination = "script";
    request.nonce = module_nonce;
    request.parser_inserted = module_parser_inserted;
    FetchOutcome const outcome = perform_fetch(*this, request);
    if (!outcome.ok) {
        error = outcome.error.empty() ? std::string("it could not be fetched") : outcome.error;
        return std::nullopt;
    }
    if (outcome.status < 200 || outcome.status > 299) {
        error = "the server answered " + std::to_string(outcome.status);
        return std::nullopt;
    }
    std::string const* const content_type = net::find_header(outcome.headers, "content-type");
    std::string const essence = content_type != nullptr ? mime_essence(*content_type) : std::string();
    if (!is_javascript_type(essence)) {
        error = "its type is " + (essence.empty() ? std::string("unknown") : essence) + ", not a JavaScript type";
        return std::nullopt;
    }
    std::string source(outcome.body.begin(), outcome.body.end());
    if (source.starts_with("\xEF\xBB\xBF"))
        source.erase(0, 3);
    ++stats.external_fetched;
    return source;
}

// The module half of §4.12.1.1: the graph is fetched, parsed and loaded
// now, in the element's credentials mode; a failure anywhere in it is the
// element's error event and a console line. A parser-inserted module
// without `async` then waits for the parse, in document order with the
// deferred classic scripts; an `async` one, or one a script inserted,
// runs as soon as its graph is loaded — with a synchronous loader, now.
void Realm::Internals::prepare_module_script(dom::Element& script, bool from_parser)
{
    dom::Attr const* const cross = script.find_attribute("crossorigin");
    module_credentials_include = cross != nullptr && ascii_lower(trimmed(cross->value)) == "use-credentials";
    module_nonce = attribute_or_empty(script, "nonce");
    module_parser_inserted = from_parser;
    js::ModuleRecord* record = nullptr;
    std::string name;
    std::string error;
    if (dom::Attr const* src = script.find_attribute("src")) {
        std::optional<net::Url> const resolved = src->value.empty() ? std::nullopt : net::parse_url(src->value, &base_url());
        if (!resolved) {
            error = "its src is not a URL";
            name = src->value;
        } else {
            name = resolved->serialize();
            record = interpreter.find_module(name);
            if (record == nullptr) {
                std::optional<std::string> const source = fetch_module_source(name, module_credentials_include, error);
                if (source) {
                    record = interpreter.parse_module(js::utf16_from_utf8(*source), name);
                    if (record == nullptr)
                        error = interpreter.describe(interpreter.take_exception());
                }
            }
        }
        if (record == nullptr)
            ++stats.external_failed;
    } else {
        std::string const text = html::text_content(script);
        if (inline_refused(net::InlineKind::Script, module_nonce, text)) {
            ++stats.scripts_refused;
            return;
        }
        name = inline_module_key();
        inline_module_bases.emplace(name, url);
        record = interpreter.parse_module(js::utf16_from_utf8(text), name);
        if (record == nullptr)
            error = interpreter.describe(interpreter.take_exception());
    }
    if (record != nullptr && !interpreter.load_module(*record)) {
        error = interpreter.describe(interpreter.take_exception());
        record = nullptr;
    }
    if (record == nullptr) {
        console("error", "module script " + name + " could not be loaded: " + error);
        realm.dispatch_event(&script, "error");
        return;
    }
    if (from_parser && !script.has_attribute("async")) {
        deferred_scripts.push_back(PendingScript { &script, std::string(), std::move(name), record });
        return;
    }
    execute_module(script, *record, name);
}

// §8.1.7.3.2 "run a module script": linked if it never was, evaluated,
// its promise watched — a rejection is the module's uncaught error,
// reported once — and, for an external module, the load event, the way a
// classic script gets it. document.currentScript is null throughout.
void Realm::Internals::execute_module(dom::Element& script, js::ModuleRecord& record, std::string const& name)
{
    ++stats.scripts_run;
    ++stats.modules_run;
    dom::Element* const previous = current_script;
    current_script = nullptr;
    bool failed = false;
    ++ignore_destructive_writes;
    {
        Entry const entry(*this);
        if (record.status() == js::ModuleRecord::Status::Unlinked && !interpreter.link_module(record)) {
            report_uncaught(interpreter.take_exception(), name);
            failed = true;
        } else if (std::optional<js::Value> const promise = interpreter.evaluate_module(record)) {
            watch_module_evaluation(*promise, name);
        } else {
            if (!interpreter.terminated())
                report_uncaught(interpreter.take_exception(), name);
            failed = true;
        }
    }
    --ignore_destructive_writes;
    if (failed)
        ++stats.scripts_failed;
    current_script = previous;
    if (script.has_attribute("src") && !interpreter.terminated())
        realm.dispatch_event(&script, "load");
}

// The module map and import.meta of a window's or a worker's realm: its keys
// are URLs, and the realm resolves and fetches modules for the engine (§8.1.7).
void Realm::Internals::install_module_support()
{
    if (module_hooks_installed)
        return;
    module_hooks_installed = true;
    install_module_hooks();
    // HostGetImportMetaProperties: a module's `import.meta.url` is its own
    // URL, which is the key the module map named it by, except for an
    // inline module, whose URL is the document's.
    interpreter.set_module_meta_hook([](js::Interpreter& realm_interpreter, js::ModuleRecord& record, js::Object& meta) {
        Internals const& internals = internals_of(realm_interpreter);
        auto const inline_base = internals.inline_module_bases.find(record.key());
        std::string const url_text = inline_base != internals.inline_module_bases.end() ? inline_base->second.serialize() : record.key();
        meta.put(realm_interpreter.key("url"), js::Value::string(realm_interpreter.string(url_text)), js::default_attributes);
        // import.meta.resolve(specifier) (§8.1.6.9): the URL an import of
        // it from this module would be for, the import map consulted.
        js::Heap::NoCollect const guard(realm_interpreter.heap());
        std::string const key = record.key();
        js::NativeFunction* const resolve = realm_interpreter.new_native("resolve", 1,
            [key](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                Internals& asking = internals_of(interp);
                std::optional<std::string> const specifier = asking.to_utf8(js::argument(args, 0));
                if (!specifier)
                    return std::nullopt;
                std::string error;
                std::optional<net::Url> const resolved = resolve_module_specifier(asking.import_map, *specifier, asking.module_base_of(key), error);
                if (!resolved)
                    return interp.throw_type_error(error);
                return asking.string(resolved->serialize());
            });
        meta.put(realm_interpreter.key("resolve"), js::Value::object(resolve), js::default_attributes);
    });
}

namespace {

// The threads the engine's work off a page's thread runs on: two, for
// every agent of the process, kept until it ends.
class OffThreadPool {
public:
    OffThreadPool()
    {
        // Made first, so that it ends after these threads: a compile
        // still running as the process ends uses it.
        (void)wasm::TypeRegistry::the();
        for (int i = 0; i < 2; ++i)
            m_threads.emplace_back([this] { run(); });
    }
    ~OffThreadPool()
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        for (platform::ScriptThread& thread : m_threads)
            thread.join();
    }
    void post(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_jobs.push_back(std::move(job));
        }
        m_wake.notify_one();
    }

private:
    void run()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
                if (m_stop && m_jobs.empty())
                    return;
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }
            job();
        }
    }
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::function<void()>> m_jobs;
    bool m_stop = false;
    std::vector<platform::ScriptThread> m_threads;
};

OffThreadPool& off_thread_pool()
{
    static OffThreadPool pool;
    return pool;
}

}

// The engine's work off this realm's thread (Interpreter::run_off_thread):
// on the pool, its end handed back as one of the agent's remote tasks — or,
// where nothing can wake this agent's loop for it (a headless run, a test),
// here and now, as deterministic as before.
void install_off_thread(Realm::Internals& in)
{
    in.interpreter.run_off_thread = [tasks = in.agent.remote_tasks, jobs = in.agent.off_thread_jobs](std::function<void()> work,
                                        std::function<void()> done) {
        bool can_wake = false;
        {
            std::lock_guard<std::mutex> const lock(tasks->mutex);
            can_wake = static_cast<bool>(tasks->wake);
        }
        if (!can_wake) {
            work();
            done();
            return;
        }
        jobs->fetch_add(1);
        off_thread_pool().post([tasks, jobs, work = std::move(work), done = std::move(done)]() mutable {
            work();
            std::function<void()> wake;
            {
                std::lock_guard<std::mutex> const lock(tasks->mutex);
                tasks->tasks.push_back([jobs, done = std::move(done)] {
                    jobs->fetch_sub(1);
                    done();
                });
                wake = tasks->wake;
            }
            if (wake)
                wake();
        });
    };
}

std::optional<std::string> Realm::Internals::run_top_level_module(std::string_view source, std::string const& name)
{
    install_module_support();
    ++stats.scripts_run;
    ++stats.modules_run;
    Entry const entry(*this);
    std::string text(source);
    if (text.starts_with("\xEF\xBB\xBF"))
        text.erase(0, 3);
    // The graph fetched, parsed and linked: a failure anywhere in it is the
    // script's failure to be had, which the caller reports.
    js::ModuleRecord* record = interpreter.find_module(name);
    if (record == nullptr)
        record = interpreter.parse_module(js::utf16_from_utf8(text), name);
    bool ok = record != nullptr && interpreter.load_module(*record);
    if (ok && record->status() == js::ModuleRecord::Status::Unlinked)
        ok = interpreter.link_module(*record);
    if (!ok) {
        ++stats.scripts_failed;
        if (interpreter.terminated())
            return std::string("stopped");
        return interpreter.describe(interpreter.take_exception());
    }
    // Evaluated: what it throws is its uncaught error, reported here.
    if (std::optional<js::Value> const promise = interpreter.evaluate_module(*record)) {
        watch_module_evaluation(*promise, name);
    } else {
        if (!interpreter.terminated())
            report_uncaught(interpreter.take_exception(), name);
        ++stats.scripts_failed;
    }
    return std::nullopt;
}

void Realm::Internals::watch_module_evaluation(js::Value const& promise, std::string const& name)
{
    js::Interpreter::Roots const roots(interpreter);
    interpreter.root(promise);
    js::ClosureFunction* on_rejected = interpreter.new_closure("", 1, {},
        [this, name](js::Interpreter&, js::ClosureFunction&, js::Value const&, std::span<js::Value const> arguments) -> std::optional<js::Value> {
            ++stats.scripts_failed;
            report_uncaught(arguments.empty() ? js::Value::undefined() : arguments[0], name);
            return js::Value::undefined();
        });
    interpreter.root(js::Value::object(on_rejected));
    js::Value const arguments[2] = { js::Value::undefined(), js::Value::object(on_rejected) };
    if (!interpreter.invoke(promise, interpreter.key("then"), arguments))
        interpreter.clear_exception();
}

// --- The realm ------------------------------------------------------------------------

namespace {

// --- Interfaces at first touch ---------------------------------------------------------

// The interfaces of a realm come in groups, each an installer: it defines
// its interfaces, puts their objects on the global, and now and then adds a
// member to an interface that was there before it. A window's realm
// installs the groups everything stands on as it is made, and leaves the
// rest — a whole API a document may never name — until something touches
// what the group provides: a name of its on the global, a member it adds to
// an earlier interface, or, from this side, one of its prototypes
// (Internals::prototype). What a group provides is written down nowhere:
// the first window realm of the process installs every group and notes
// what each did, and every realm after it puts those names where that one
// had them, so that a realm's keys, their order and their attributes are
// the first realm's by construction.
struct InterfaceGroup {
    char const* name;
    void (*install)(Realm::Internals&);
    bool deferrable; // an API of its own, which a realm does without until asked
};

constexpr InterfaceGroup interface_groups[] = {
    { "events", install_events, false },
    { "nodes", install_nodes, false },
    { "ranges", install_ranges, true },
    { "traversal", install_traversal, true },
    { "style", install_style, false },
    { "window", install_window, false },
    { "performance_timeline", install_performance_timeline, true },
    { "binary", install_binary, false },
    { "fetch", install_fetch, true },
    { "xhr", install_xhr, true },
    { "websockets", install_websockets, true },
    { "broadcast_channel", install_broadcast_channel, true },
    { "font_face", install_font_face, true },
    { "tasks", install_tasks, false },
    { "origin", install_origin, true },
    { "trusted_types", install_trusted_types, true },
    // A worker's realm has the groups above and then its own scope.
    { "workers", install_workers, true },
    // A window's alone from here on.
    { "selection", install_selection, true },
    { "notifications", install_notifications, true },
    { "media", install_media, true },
    { "media_streams", install_media_streams, true },
    { "permissions_policy", install_permissions_policy, true },
    { "webaudio", install_webaudio, true },
    { "geometry", install_geometry, true },
    { "svg", install_svg, true },
    { "canvas", install_canvas, true },
    { "webgl", install_webgl, true },
    // Last of the element machinery: it makes HTMLElement constructible,
    // which every element interface must already exist for.
    { "custom_elements", install_custom_elements, false },
    { "shadow_dom", install_shadow_dom, false },
    { "element_internals", install_element_internals, true },
    { "event_interfaces", install_event_interfaces, true },
    { "mutation_observer", install_mutation_observer, true },
    { "intersection", install_intersection_observer, true },
    { "resize_observer", install_resize_observer, true },
    { "indexeddb", install_indexeddb, true },
    { "cssom", install_cssom, true },
    { "animations", install_animations, true },
    { "streams", install_streams, false },
    { "web_apis", install_web_apis, false }, // works with what streams keeps
    { "file_system", install_file_system, false },
};
constexpr std::size_t group_count = std::size(interface_groups);
constexpr std::size_t groups_of_a_worker = 15;
// A worker has the first fifteen, through "origin". The count is a place in
// the table: a group put in above it moves the last of them out of the
// worker (Notification, put in there on 2026-11-05, cost workers their
// Origin), so the place is held to its name.
static_assert(std::string_view(interface_groups[groups_of_a_worker - 1].name) == "origin",
    "a group was added among a worker's: put it below them, or move the count with it");

// A group in a realm: installed (or never put off), waiting to be asked
// for, or being installed now.
enum : std::uint8_t {
    GroupInstalled = 0,
    GroupWaiting = 1,
    GroupRunning = 2,
};

// What one group provides, as the first window realm had it.
struct ProvidedBy {
    struct Name {
        std::string key;
        std::uint8_t attributes = 0;
    };
    struct Member {
        std::string interface; // an earlier group's
        bool on_constructor = false; // on the interface object rather than its prototype
        std::string key;
        std::uint8_t attributes = 0;
    };
    std::vector<Name> globals; // in the order it adds them, with the attributes they end with
    std::vector<std::string> interfaces;
    std::vector<Member> members; // added to interfaces that were there before it, in order
    bool deferred = false; // nothing it did has to be done as the realm is made
};

struct GroupTable {
    std::mutex mutex;
    bool learning = false; // under the mutex: a realm is installing everything and taking notes
    std::atomic<bool> learned { false }; // the notes are whole, and never change again
    std::array<ProvidedBy, group_count> groups;
    std::unordered_map<std::string, std::uint8_t> by_interface;
    std::unordered_map<std::string, std::uint8_t> by_key; // a global's name, or a member's
};

GroupTable& group_table()
{
    static GroupTable table;
    return table;
}

js::Object* interface_object(Realm::Internals& in, std::string const& name)
{
    js::PropertyRef const own = in.realm_record->intrinsics.global->peek_own(in.interpreter.key(name));
    return own != nullptr && !own->lazy && !own->accessor && own->value.is_object() ? own->value.as_object() : nullptr;
}

std::vector<js::PropertyKey> keys_held(js::Object const& object)
{
    std::vector<js::PropertyKey> keys;
    keys.reserve(object.properties().size());
    for (js::Property const& property : object.properties())
        keys.push_back(property.key);
    return keys;
}

// Installs a group and notes what it added: to the global, to the realm's
// interfaces, and to the interfaces that were there before it.
void learn_group(Realm::Internals& in, std::size_t index, ProvidedBy& provided)
{
    struct Held {
        std::string interface;
        bool on_constructor;
        js::Object* object;
        std::vector<js::PropertyKey> keys;
    };
    js::Object& global = *in.realm_record->intrinsics.global;
    std::vector<js::PropertyKey> const global_before = keys_held(global);
    std::vector<Held> before;
    before.reserve(in.prototypes.size() * 2);
    for (auto const& [name, prototype] : in.prototypes) {
        before.push_back(Held { name, false, prototype, keys_held(*prototype) });
        if (js::Object* const constructor = interface_object(in, name))
            before.push_back(Held { name, true, constructor, keys_held(*constructor) });
    }
    std::size_t const interfaces_before = in.prototypes.size();
    interface_groups[index].install(in);

    provided.deferred = true;
    auto const added = [](js::Object const& object, std::vector<js::PropertyKey> const& held, auto const& note) {
        for (js::Property const& property : object.properties()) {
            if (std::find(held.begin(), held.end(), property.key) == held.end())
                note(property);
        }
    };
    // A name that is not a plain string cannot be promised by name: the
    // group is then installed with the realm, like the ones that must be.
    added(global, global_before, [&](js::Property const& property) {
        if (!property.key.is_atom())
            provided.deferred = false;
        else
            provided.globals.push_back(ProvidedBy::Name { property.key.as_atom()->to_utf8(), property.attributes });
    });
    if (in.prototypes.size() != interfaces_before) {
        std::unordered_set<std::string_view> known;
        for (Held const& held : before)
            known.insert(held.interface);
        for (auto const& [name, prototype] : in.prototypes) {
            if (!known.contains(name))
                provided.interfaces.push_back(name);
        }
        std::sort(provided.interfaces.begin(), provided.interfaces.end());
    }
    for (Held const& held : before) {
        if (held.object->properties().size() == held.keys.size())
            continue;
        added(*held.object, held.keys, [&](js::Property const& property) {
            // (A function's own length, name and prototype take their room
            // when first looked at: nothing the group added.)
            js::WellKnownAtoms const& atoms = in.interpreter.atoms();
            if (held.on_constructor && property.key.is_atom()
                && (property.key.as_atom() == atoms.length || property.key.as_atom() == atoms.name || property.key.as_atom() == atoms.prototype))
                return;
            if (!property.key.is_atom())
                provided.deferred = false;
            else
                provided.members.push_back(
                    ProvidedBy::Member { held.interface, held.on_constructor, property.key.as_atom()->to_utf8(), property.attributes });
        });
    }
}

// The notes made whole, once the realm that took them is: each global's
// name with the attributes the window's pass left it, the names by group —
// and a group is put off only when every name of its is its alone, and
// what it adds to is an interface every realm has from the start.
void finish_learning(Realm::Internals& in, GroupTable& table)
{
    js::Object& global = *in.realm_record->intrinsics.global;
    std::unordered_set<std::string> late; // the interfaces only a group that may be put off has
    for (std::size_t i = 0; i < group_count; ++i) {
        if (interface_groups[i].deferrable)
            late.insert(table.groups[i].interfaces.begin(), table.groups[i].interfaces.end());
    }
    for (std::size_t i = 0; i < group_count; ++i) {
        ProvidedBy& provided = table.groups[i];
        if (!provided.deferred)
            continue;
        for (ProvidedBy::Name& name : provided.globals) {
            js::PropertyRef const own = global.peek_own(in.interpreter.key(name.key));
            if (own != nullptr)
                name.attributes = own->attributes;
            if (!table.by_key.emplace(name.key, static_cast<std::uint8_t>(i)).second)
                provided.deferred = false;
        }
        for (ProvidedBy::Member const& member : provided.members) {
            auto const [at, fresh] = table.by_key.emplace(member.key, static_cast<std::uint8_t>(i));
            if ((!fresh && at->second != i) || late.contains(member.interface))
                provided.deferred = false;
        }
    }
    // What a group that is not put off after all had claimed is let go.
    std::erase_if(table.by_key, [&table](auto const& entry) { return !table.groups[entry.second].deferred; });
    for (std::size_t i = 0; i < group_count; ++i) {
        if (!table.groups[i].deferred)
            continue;
        for (std::string const& name : table.groups[i].interfaces)
            table.by_interface.emplace(name, static_cast<std::uint8_t>(i));
    }
    // SASHFOLD_REALM_GROUPS=1: what each group that is put off provides.
    if (char const* const said = std::getenv("SASHFOLD_REALM_GROUPS"); said != nullptr && said[0] == '1') {
        for (std::size_t i = 0; i < group_count; ++i) {
            ProvidedBy const& provided = table.groups[i];
            if (!interface_groups[i].deferrable)
                continue;
            std::cerr << "group " << interface_groups[i].name << (provided.deferred ? ": put off" : ": installed with the realm") << "; "
                      << provided.interfaces.size() << " interfaces, " << provided.globals.size() << " names on the global, "
                      << provided.members.size() << " members added to earlier interfaces\n";
            for (ProvidedBy::Member const& member : provided.members)
                std::cerr << "  " << member.interface << (member.on_constructor ? "." : ".prototype.") << member.key << "\n";
        }
    }
}

bool install_group(Realm::Internals& in, std::size_t index);

// What stands in a realm for a name a waiting group provides: looked at for
// the first time, the group is installed, and what it put there is the
// property — or nothing, for a name it does not define in this realm.
js::Value group_member(js::Object& holder, js::PropertyKey const& key, js::RealmRecord& realm)
{
    auto* const host = static_cast<Realm*>(realm.host_defined);
    if (host == nullptr || !key.is_atom())
        return js::Value::undefined();
    GroupTable const& table = group_table();
    auto const group = table.by_key.find(key.as_atom()->to_utf8());
    // Being installed now: the installer itself looked the name up before
    // defining it, and finds what it would have found — nothing there yet.
    if (group == table.by_key.end() || !install_group(host->internals(), group->second))
        return js::Value::undefined();
    js::PropertyRef const now = holder.peek_own(key);
    if (now == nullptr)
        return js::Value::undefined();
    if (now->lazy == js::Property::NotLazy && !now->accessor && now->value.is_undefined()) {
        holder.remove_own(key);
        return js::Value::undefined();
    }
    return now->lazy == js::Property::NotLazy && !now->accessor ? now->value : js::Value::undefined();
}

// Puts a waiting group's names where the first realm had them, each to
// install the group when something first looks at it.
void promise_group(Realm::Internals& in, std::size_t index)
{
    ProvidedBy const& provided = group_table().groups[index];
    js::Interpreter& interpreter = in.interpreter;
    js::Object& global = *in.realm_record->intrinsics.global;
    js::RealmRecord& realm = *in.realm_record;
    for (ProvidedBy::Name const& name : provided.globals)
        global.put_lazy_value(interpreter.key(name.key), group_member, realm, name.attributes);
    for (ProvidedBy::Member const& member : provided.members) {
        auto const found = in.prototypes.find(member.interface);
        if (found == in.prototypes.end())
            continue;
        js::Object* const holder = member.on_constructor ? interface_object(in, member.interface) : found->second;
        if (holder != nullptr)
            holder->put_lazy_value(interpreter.key(member.key), group_member, realm, member.attributes);
    }
    in.interface_groups[index] = GroupWaiting;
    ++interpreter.heap().lazy_census().groups_described;
}

// Installs a group a realm put off; false when there is nothing to install
// — it is installed, or is being installed by whoever asked first.
bool install_group(Realm::Internals& in, std::size_t index)
{
    if (index >= in.interface_groups.size() || in.interface_groups[index] != GroupWaiting)
        return false;
    in.interface_groups[index] = GroupRunning;
    ProvidedBy const& provided = group_table().groups[index];
    js::Interpreter& interpreter = in.interpreter;
    // Whoever asked may have only looked a property or a prototype up, and
    // holds what it holds: nothing is collected under it. The group's
    // objects are the realm's own, whichever realm's code asked.
    js::Heap::NoCollect const no_collect(interpreter.heap());
    js::Interpreter::RealmScope const inside(interpreter, in.realm_record);
    interface_groups[index].install(in);
    js::Object& global = *in.realm_record->intrinsics.global;
    // The window's members among what it defined go behind the window's
    // checks, as the realm's making put the rest (which, for a group asked
    // for while the realm is still being made, is yet to come and does
    // these too); and a name it did not define in this realm is promised
    // no longer.
    auto const settle = [&](js::Object& holder, std::string const& name) {
        js::PropertyKey const key = interpreter.key(name);
        js::PropertyRef const own = holder.peek_own(key);
        if (own != nullptr && own->lazy == js::Property::LazyValue && own->lazy_make == group_member)
            holder.remove_own(key);
        return key;
    };
    for (ProvidedBy::Name const& name : provided.globals) {
        js::PropertyKey const key = settle(global, name.key);
        if (in.window_shaped)
            shape_window_member(in, key);
    }
    for (ProvidedBy::Member const& member : provided.members) {
        auto const found = in.prototypes.find(member.interface);
        if (found == in.prototypes.end())
            continue;
        if (js::Object* const holder = member.on_constructor ? interface_object(in, member.interface) : found->second)
            settle(*holder, member.key);
    }
    in.interface_groups[index] = GroupInstalled;
    ++interpreter.heap().lazy_census().groups_run;
    return true;
}

// Every interface a document's realm has, made with that realm current —
// or, for the groups a window's realm can do without, promised.
void install_interfaces(Realm::Internals& in)
{
    // What the global object has before the Web's interfaces: the language's
    // own globals, which are no window's members.
    std::vector<js::PropertyKey> const language_globals = in.interpreter.global()->own_keys();
    // SASHFOLD_REALM_PROFILE=1: what each installer cost this realm on
    // stderr — its time, what it added to the script heap, and what the
    // process's resident set grew by meanwhile (the C++ side: closures,
    // tables, a parsed program) — since every frame and worker pays for a
    // realm, and these say where.
    static bool const profile = [] { char const* v = std::getenv("SASHFOLD_REALM_PROFILE"); return v != nullptr && v[0] == '1'; }();
    auto step = [&](char const* name, auto const& install) {
        if (!profile) {
            install();
            return;
        }
        auto const t = std::chrono::steady_clock::now();
        std::size_t const rss = platform::resident_set_bytes();
        std::size_t const heap = in.interpreter.heap().bytes_allocated();
        install();
        std::cerr << "realm: " << name << " " << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count()
                  << " ms, heap " << (static_cast<long>(in.interpreter.heap().bytes_allocated()) - static_cast<long>(heap)) / 1024
                  << " KB, rss " << (static_cast<long>(platform::resident_set_bytes()) - static_cast<long>(rss)) / 1024 << " KB\n";
    };
    // A window's realm puts groups off once the process knows what each
    // provides; the first one to come while it does not installs them all
    // and takes the notes. A worker's realm, and every realm where nothing
    // is put off (SASHFOLD_LAZY=0), installs what it has.
    GroupTable& table = group_table();
    bool promising = false;
    bool learning = false;
    if (js::lazy_natives() && in.worker == nullptr) {
        promising = table.learned.load(std::memory_order_acquire);
        if (!promising) {
            std::lock_guard<std::mutex> const lock(table.mutex);
            learning = !table.learning;
            table.learning = true;
        }
    }
    if (promising)
        in.interface_groups.assign(group_count, GroupInstalled);
    for (std::size_t i = 0; i < group_count; ++i) {
        if (in.worker != nullptr && i == groups_of_a_worker) {
            // A worker's scope is its own global object: no WindowProxy stands in
            // front of it, and no other origin ever reaches it. It may start
            // workers of its own (a dedicated Worker; SharedWorker is a window's).
            step("workers", [&] { install_workers(in); });
            install_worker_scope(in, language_globals);
            install_indexeddb(in);
            install_streams(in);
            install_file_system(in);
            step("geometry", [&] { install_geometry(in); });
            step("canvas", [&] { install_canvas(in); });
            return;
        }
        InterfaceGroup const& group = interface_groups[i];
        if (promising && table.groups[i].deferred)
            step(group.name, [&] { promise_group(in, i); });
        else if (learning && group.deferrable)
            step(group.name, [&] { learn_group(in, i, table.groups[i]); });
        else
            step(group.name, [&] { group.install(in); });
    }
    step("window_proxy", [&] { install_window_proxy(in, language_globals); });
    if (in.hooks.extension)
        step("extension_api", [&] { install_extension_api(in); });
    if (in.hooks.own_page_request)
        step("own_page", [&] { install_own_page(in); });
    if (learning) {
        finish_learning(in, table);
        table.learned.store(true, std::memory_order_release);
    }
}

// The host's half of HostPromiseRejectionTracker (HTML §8.1.7.3), on the
// interpreter this realm shares with the others of its agent: a drain that
// leaves rejections unhandled has them reported in a task of this realm's
// — each an unhandledrejection event at the window of the realm it came
// from, printed unless the page cancels it — and a handler coming to one
// reported is a rejectionhandled event, in a task of its own.
void install_rejection_tracker(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    // A task per checkpoint that left rejections, queued as it ends — after
    // everything the script queued, before anything queued later — each
    // reporting its own checkpoint's batch (HTML §8.1.7.3 "notify about
    // rejected promises").
    interpreter.on_rejections_pending = [&in] {
        in.post_task([&in] {
            Realm::Internals::Entry const entry(in);
            in.interpreter.report_unhandled_rejections();
        });
    };
    interpreter.on_unhandled_rejection = [](js::PromiseObject& promise, js::RealmRecord* record) {
        Realm* const realm = record ? static_cast<Realm*>(record->host_defined) : nullptr;
        if (realm == nullptr || realm->internals().ended || realm->internals().discarded)
            return false;
        return notify_rejection(realm->internals(), promise, "unhandledrejection");
    };
    interpreter.on_rejection_handled = [](js::PromiseObject& promise, js::RealmRecord* record) {
        Realm* const realm = record ? static_cast<Realm*>(record->host_defined) : nullptr;
        if (realm == nullptr || realm->internals().ended || realm->internals().discarded)
            return;
        Realm::Internals& owner = realm->internals();
        auto held = std::make_shared<js::Persistent>(owner.interpreter.heap(), js::Value::object(&promise));
        owner.post_task([&owner, held] {
            notify_rejection(owner, *static_cast<js::PromiseObject*>(held->value().as_object()), "rejectionhandled");
        });
    };
}

// HostGetCodeForEval (Trusted Types): eval of a TrustedScript runs the code
// it carries, as a page under require-trusted-types-for hands eval its code.
void install_eval_hook(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    interpreter.on_code_for_eval = [&interpreter](js::Value const& value) -> std::optional<js::JsString*> {
        std::optional<std::string> const code = trusted_script_code(value);
        if (!code)
            return std::nullopt;
        return interpreter.string(*code);
    };
}

// Lets every wrapper of a document's nodes go of its node, the document's own
// and those of every node it owns, in its tree or not: the realm ending before
// the heap they live in takes the document with it.
void detach_wrappers(dom::Document& document)
{
    auto const detach = [](dom::Node& node) {
        if (node.wrapper) {
            static_cast<NodeWrapper*>(node.wrapper)->detach();
            node.wrapper = nullptr;
        }
    };
    detach(document);
    for (std::unique_ptr<dom::Node> const& owned : document.owned_nodes())
        detach(*owned);
}

} // namespace

js::Object* Realm::Internals::deferred_prototype(std::string_view name) const
{
    GroupTable const& table = group_table();
    auto const group = table.by_interface.find(std::string(name));
    if (group == table.by_interface.end() || !install_group(const_cast<Internals&>(*this), group->second))
        return nullptr;
    auto const it = prototypes.find(std::string(name));
    return it == prototypes.end() ? nullptr : it->second;
}

Realm::Realm(dom::Document& document, net::Url url, HostHooks hooks)
    : m_internals(std::make_unique<Internals>(*this, document, std::move(url), std::move(hooks)))
{
    Internals& in = *m_internals;
    js::Interpreter& interpreter = in.interpreter;
    interpreter.current_realm()->host_defined = this;
    if (in.hooks.policy) {
        for (std::string const& directive : in.hooks.policy->sandbox_directives())
            in.sandbox_flags |= parse_sandboxing_directive(directive);
    }
    interpreter.heap().add_root_provider(this);
    interpreter.on_console = [this](std::string_view level, std::string_view message) {
        m_internals->console(level, message);
    };
    // HostEnsureCanCompileStrings: the policy of the document whose realm is
    // running has its say on eval and Function, and on a string a timer
    // would compile.
    interpreter.on_compile_strings = [&interpreter]() { return internals_of(interpreter).compile_strings_refusal(); };
    interpreter.on_compile_wasm = [&interpreter]() { return internals_of(interpreter).compile_wasm_refusal(); };
    // A window's agent may not block (Atomics.wait throws); SharedArrayBuffer
    // is shown only to a cross-origin isolated one.
    interpreter.can_block = false;
    if (!in.hooks.cross_origin_isolated)
        interpreter.hide_shared_array_buffer();
    interpreter.on_webassembly_namespace = [&interpreter](js::Object& webassembly) { install_wasm_streaming(interpreter, webassembly); };
    install_rejection_tracker(in);
    install_eval_hook(in);
    // The module map is the document's: its keys are URLs, and the realm
    // resolves and fetches modules for the engine (§8.1.7).
    in.install_module_support();
    install_off_thread(in);
    if (in.hooks.should_stop)
        interpreter.set_interrupt([this] { return m_internals->hooks.should_stop(); });
    interpreter.heap().set_limit(in.hooks.js_heap_limit);
    // SASHFOLD_TRACE_GC=1: every collection of this page's heap on stderr
    // as it ends — what it took, what it kept, what it swept — so that a
    // page that spends its time collecting shows where and how often.
    if (char const* const trace = std::getenv("SASHFOLD_TRACE_GC"); trace != nullptr && trace[0] == '1') {
        interpreter.heap().set_on_collect([](js::Heap::Collection const& collection) {
            auto const mb = [](std::size_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
            std::cerr << std::fixed << std::setprecision(1) << "sashfold: gc #" << collection.number << " " << collection.ms
                      << " ms \xe2\x80\x94 live " << collection.live_cells << " cells " << mb(collection.live_bytes)
                      << " MB, swept " << collection.swept_cells << " cells " << mb(collection.swept_bytes)
                      << " MB, next past " << mb(collection.threshold) << " MB\n";
            auto const by_kind = [&mb](char const* what, std::vector<js::Heap::Collection::Kind> const& kinds) {
                std::cerr << "sashfold:   " << what;
                for (js::Heap::Collection::Kind const& kind : kinds)
                    std::cerr << " " << kind.name << " " << kind.cells << " = " << mb(kind.bytes) << " MB;";
                std::cerr << "\n";
            };
            by_kind("swept:", collection.swept_kinds);
            by_kind("live:", collection.live_kinds);
        });
    }
    // A script's recursion is measured against the stack of the thread the
    // realm is made on, which is the one it runs on.
    interpreter.set_stack_budget(platform::js_stack_budget_for(platform::current_thread_stack_bytes()));
    in.time_origin = in.hooks.time_origin.value_or(in.now());
    in.agent.page = &in;
    install_interfaces(in);
    begin_page_history(in);
    // A tab opened by a page, or one that opened windows: this document is
    // now the one the other side reaches.
    attach_opener_links(in);
}

Realm::Realm(Internals& parent, dom::Element& container, dom::Document& document, net::Url url, HostHooks hooks)
    : m_internals(std::make_unique<Internals>(*this, parent.agent, document, std::move(url), std::move(hooks)))
{
    // The agent's own hooks stay its page's; this is one more realm in it.
    Internals& in = *m_internals;
    in.parent_realm = parent.is_desk ? nullptr : &parent;
    in.holder = &parent;
    in.auxiliary = parent.new_window;
    // In an isolated page's cluster: a same-origin frame with an embedder
    // policy of its own (an inheriting one has its parent's).
    in.hooks.cross_origin_isolated = parent.hooks.cross_origin_isolated
        && in.origin_url.serialize_origin() == parent.origin_url.serialize_origin()
        && (in.hooks.policy == nullptr || in.hooks.policy->embedder_policy() != net::EmbedderPolicy::UnsafeNone);
    in.frame_element = &container;
    in.realm_record->host_defined = this;
    in.interpreter.heap().add_root_provider(this);
    in.time_origin = in.now();
    // Its interfaces are made of its own intrinsics.
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    install_interfaces(in);
}

Realm::Realm(WorkerScope scope, dom::Document& document, net::Url url, HostHooks hooks)
    : m_internals(std::make_unique<Internals>(*this, document, std::move(url), std::move(hooks)))
{
    Internals& in = *m_internals;
    in.worker = scope.runtime;
    in.worker_name = std::move(scope.name);
    in.origin_url = std::move(scope.origin);
    in.agent_cluster = std::move(scope.agent_cluster);
    js::Interpreter& interpreter = in.interpreter;
    interpreter.current_realm()->host_defined = this;
    interpreter.heap().add_root_provider(this);
    interpreter.on_console = [this](std::string_view level, std::string_view message) {
        m_internals->console(level, message);
    };
    interpreter.on_compile_strings = [&interpreter]() { return internals_of(interpreter).compile_strings_refusal(); };
    interpreter.on_compile_wasm = [&interpreter]() { return internals_of(interpreter).compile_wasm_refusal(); };
    // SharedArrayBuffer is shown only to a cross-origin isolated worker.
    if (!in.hooks.cross_origin_isolated)
        interpreter.hide_shared_array_buffer();
    interpreter.on_webassembly_namespace = [&interpreter](js::Object& webassembly) { install_wasm_streaming(interpreter, webassembly); };
    install_rejection_tracker(in);
    install_eval_hook(in);
    // A module worker's graph, and import() in any worker.
    in.install_module_support();
    install_off_thread(in);
    if (in.hooks.should_stop)
        interpreter.set_interrupt([this] { return m_internals->hooks.should_stop(); });
    // A worker's heap is its own, under a ceiling of the same height as its page's.
    js::Heap& worker_heap = interpreter.heap();
    worker_heap.set_limit(in.hooks.js_heap_limit);
    interpreter.set_stack_budget(platform::js_stack_budget_for(platform::current_thread_stack_bytes()));
    in.time_origin = in.now();
    // A worker has no document to show: nothing of it is ever loading.
    in.ready_state = "complete";
    install_interfaces(in);
}

void Realm::Internals::post_task(std::function<void()> task)
{
    agent.tasks.push_back(Task { agent.next_sequence++, this, std::move(task) });
}

Realm::Realm(World, Internals& main, std::string name, HostHooks hooks)
    : m_internals(std::make_unique<Internals>(*this, main.agent, *main.document, main.url, std::move(hooks)))
{
    // One more realm in the document's agent, over the document itself:
    // its origin, its place among the frames and its clock are the
    // document's own realm's.
    Internals& in = *m_internals;
    in.world_of = &main;
    in.world_name = std::move(name);
    in.origin_url = main.origin_url;
    attach_storage(in);
    in.opaque_origin_id = document_origin(main).opaque_id;
    in.domain.share(main.domain);
    in.sandbox_flags = main.sandbox_flags;
    in.parent_realm = main.parent_realm;
    in.frame_element = main.frame_element;
    in.holder = main.holder;
    in.auxiliary = main.auxiliary;
    in.hooks.cross_origin_isolated = main.hooks.cross_origin_isolated;
    in.realm_record->host_defined = this;
    in.interpreter.heap().add_root_provider(this);
    in.time_origin = main.time_origin;
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    install_interfaces(in);
    // The window this world has of a frame stays one object through every
    // document the frame shows, as the page's own does.
    if (in.holder == nullptr || in.frame_element == nullptr)
        return;
    auto const navigable = in.holder->navigables.find(in.frame_element);
    if (navigable == in.holder->navigables.end())
        return;
    auto& proxies = navigable->second.world_proxies;
    auto const known = std::find_if(proxies.begin(), proxies.end(), [&in](auto const& one) { return one.first == in.world_name; });
    if (known == proxies.end()) {
        proxies.emplace_back(in.world_name, static_cast<WindowProxyObject*>(in.realm_record->global_this));
        return;
    }
    known->second->stand_for(*in.realm_record);
    in.interpreter.set_global_this(*in.realm_record, known->second);
}

Realm::Internals& Realm::Internals::in_world_of(Internals& asking)
{
    Internals& main = main_world();
    if (asking.world_of == nullptr || main.ended || main.discarded)
        return main;
    if (&asking.main_world() == &main)
        return asking;
    if (Realm* const there = main.realm.existing_world(asking.world_name))
        return there->internals();
    if (asking.hooks.world_over) {
        if (Realm* const made = asking.hooks.world_over(main.realm))
            return made->internals();
    }
    return main.realm
        .world(asking.world_name,
            [&main] {
                HostHooks theirs = main.hooks;
                theirs.before_scripts = nullptr;
                theirs.content_loaded = nullptr;
                theirs.policy = nullptr;
                theirs.extension = nullptr;
                theirs.extension_message = nullptr;
                theirs.extension_call = nullptr;
                return theirs;
            })
        .internals();
}

void Realm::Internals::take_address(net::Url const& address)
{
    Internals& main = main_world();
    main.url = address;
    for (std::unique_ptr<Realm> const& world : main.worlds)
        world->internals().url = address;
}

bool Realm::Internals::javascript_url_refused(net::Url const& target)
{
    if (!hooks.policy && hooks.world_policy)
        return hooks.world_policy->inline_refusal(net::InlineKind::Script, {}, target.serialize()).has_value();
    return inline_refused(net::InlineKind::Script, {}, target.serialize());
}

Realm& Realm::world(std::string_view name, std::function<HostHooks()> const& make)
{
    Internals& main = m_internals->main_world();
    if (Realm* const there = main.realm.existing_world(name))
        return *there;
    main.worlds.push_back(std::unique_ptr<Realm>(new Realm(World {}, main, std::string(name), make ? make() : HostHooks {})));
    return *main.worlds.back();
}

Realm* Realm::existing_world(std::string_view name)
{
    Internals& main = m_internals->main_world();
    for (std::unique_ptr<Realm> const& world : main.worlds) {
        if (world->internals().world_name == name)
            return world.get();
    }
    return nullptr;
}

Realm::Realm(StandIn, Agent& agent, dom::Document& document)
    : m_internals(std::make_unique<Internals>(*this, agent, document, *net::parse_url("about:blank"), HostHooks {}))
{
    Internals& in = *m_internals;
    in.ended = true;
    in.realm_record->host_defined = this;
    in.interpreter.heap().add_root_provider(this);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    install_interfaces(in);
}

namespace {

// The agent's stand-in, made the first time a realm ends while the page lives.
Realm* stand_in_of(Agent& agent)
{
    if (!agent.stand_in) {
        agent.stand_in_document = std::make_unique<dom::Document>();
        agent.stand_in = std::make_unique<Realm>(Realm::StandIn {}, agent, *agent.stand_in_document);
    }
    return agent.stand_in.get();
}

// Ends the frames closed while the host was inside the agent's realms: the
// last entry out calls this, when nothing of theirs is on the stack.
void end_closing(Agent& agent)
{
    while (!agent.closing.empty()) {
        ChildFrame frame = std::move(agent.closing.back());
        agent.closing.pop_back();
        frame.realm.reset(); // then its document and policy, with `frame`
    }
}

// The timers and tasks of a realm and of its frames' realms, erased.
void erase_loop_work(Realm::Internals& in)
{
    std::erase_if(in.agent.timers, [&in](Timer const& timer) { return timer.owner == &in; });
    std::erase_if(in.agent.animation_frame_callbacks, [&in](Agent::AnimationFrameCallback const& callback) { return callback.owner == &in; });
    std::erase_if(in.agent.tasks, [&in](Task const& task) { return task.owner == &in; });
    drop_mutation_observers_of(in);
    for (std::unique_ptr<Realm> const& world : in.worlds)
        erase_loop_work(world->internals());
    for (ChildFrame const& listed : in.child_frames)
        erase_loop_work(listed.realm->internals());
}

// The windows of a document whose navigable is destroyed, and of every
// document in its frames: a child navigable is destroyed with the document
// it is in (HTML §7.3.1, destroying a document), so each of them is closed,
// with no parent, top or name, from now on.
void discard_windows(Realm::Internals& in)
{
    in.discarded = true;
    release_web_locks(in);
    for (std::unique_ptr<Realm> const& world : in.worlds)
        discard_windows(world->internals());
    for (ChildFrame const& listed : in.child_frames)
        discard_windows(listed.realm->internals());
}

} // namespace

Realm::Internals::HostEntry::HostEntry(Agent& the_agent)
    : agent(the_agent)
{
    ++agent.host_depth;
}

Realm::Internals::HostEntry::~HostEntry()
{
    if (--agent.host_depth == 0 && !agent.closing.empty())
        end_closing(agent);
}

Realm::~Realm()
{
    // The wrappers go with the heap, before the documents they point into:
    // the agent and its interpreter are destroyed here, the extra documents
    // after them (member order), the page's document by whoever owns it,
    // later. What this realm left on the agent's event loop goes first.
    Internals& in = *m_internals;
    if (in.own_agent)
        in.agent.ending = true;
    std::erase_if(in.agent.timers, [&in](Timer const& timer) { return timer.owner == &in; });
    std::erase_if(in.agent.animation_frame_callbacks, [&in](Agent::AnimationFrameCallback const& callback) { return callback.owner == &in; });
    std::erase_if(in.agent.tasks, [&in](Task const& task) { return task.owner == &in; });
    drop_mutation_observers_of(in);
    // Its document unloads: the workers it started end, and the blob: URLs
    // it made go with it.
    in.workers.clear();
    abort_websockets(in);
    release_web_locks(in);
    close_files(in);
    end_credential_calls(in);
    end_media_streams(in);
    in.agent.blob_urls.document_gone(in.document);
    in.media_source_urls.clear();
    // Its script worlds end first of all, and then its frames, while this
    // realm and the agent are whole.
    in.desk.reset();
    in.worlds.clear();
    in.child_frames.clear();
    if (in.own_agent) {
        in.agent.closing.clear();
        in.agent.stand_in.reset();
        in.agent.stand_in_document.reset();
        in.interpreter.clear_jobs();
    } else {
        // What the realm put off it installs now, while it can: its window
        // outlives it in whatever a script still holds of the frame, and a
        // name there answers as it always would have. (A page that is
        // closing takes its heap with it, and installs nothing.)
        if (!in.agent.ending && !in.ended) {
            for (std::size_t i = 0; i < in.interface_groups.size(); ++i)
                install_group(in, i);
            keep_streams_for_the_window(in);
        }
        // A frame's realm ends before the heap its wrappers live in: they let
        // go of the nodes they point into. Its record passes to the agent's
        // stand-in, so a native of this realm that a script still holds
        // answers from an empty document rather than from freed memory.
        if (in.world_of) {
            // A world's wrappers are its own table's, and the document's
            // own are not its to take.
            for (auto const& [node, wrapper] : in.world_wrappers)
                wrapper->detach();
            in.world_wrappers.clear();
        } else {
            detach_wrappers(*in.document);
            for (std::unique_ptr<dom::Document> const& extra : in.extra_documents)
                detach_wrappers(*extra);
        }
        // What a script still holds of this window is judged by the origin
        // it had, not by the stand-in's.
        if (!in.agent.ending && !in.ended)
            in.agent.ended_origins[in.realm_record] = snapshot_of(in);
        in.realm_record->host_defined = in.agent.ending || in.ended ? nullptr : stand_in_of(in.agent);
        in.interpreter.release_realm(in.realm_record);
    }
    in.interpreter.heap().remove_root_provider(this);
}

js::Interpreter& Realm::interpreter() { return m_internals->interpreter; }

void Realm::set_wake_loop(std::function<void()> wake)
{
    m_internals->agent.set_wake_loop(std::move(wake));
}

void Realm::trace_if_asked()
{
    js::Interpreter& interpreter = m_internals->interpreter;
    if (char const* const watch = std::getenv("SASHFOLD_THROW_TRACE"); watch != nullptr && watch[0] == '1') {
        interpreter.watch_throws([&interpreter](js::Value const& thrown) {
            // Whatever was thrown, error or not, and the functions that
            // were running when it was. Neither runs script nor touches
            // the exception being thrown, so the watcher cannot change
            // what it watches.
            std::string line = "threw: " + trace_stamp() + interpreter.stack_text(thrown);
            for (std::size_t at = line.find("\n    at "); at != std::string::npos; at = line.find("\n    at ", at))
                line.replace(at, 8, "  <- ");
            std::cerr << line << "\n";
        });
    }
    // SASHFOLD_EVAL_TRACE=1: every string a script turns into code, whole,
    // one record per line; SASHFOLD_EVAL_TRACE_DIR=<dir> keeps each as
    // <n>.js there, as it was. A program that writes its probes at run
    // time shows them nowhere else.
    char const* const watch_evals = std::getenv("SASHFOLD_EVAL_TRACE");
    char const* const keep_evals = std::getenv("SASHFOLD_EVAL_TRACE_DIR");
    if ((watch_evals != nullptr && watch_evals[0] == '1') || (keep_evals != nullptr && keep_evals[0] != '\0')) {
        std::string const directory = keep_evals != nullptr ? keep_evals : "";
        interpreter.on_compiled_string = [directory, &interpreter](std::uint64_t number, std::u16string_view kind, std::u16string_view parameters,
                                             std::u16string_view body) {
            std::string line = "compiled #" + std::to_string(number) + " " + js::utf8_from_utf16(kind) + "(" + js::utf8_from_utf16(parameters) + "): " + js::utf8_from_utf16(body);
            for (char& c : line) {
                if (c == '\n' || c == '\r')
                    c = ' ';
            }
            std::cerr << line << "\n";
            // And the functions that were running when it was compiled, as
            // the throw trace prints them: which site asked for the code.
            std::string where = interpreter.stack_text(js::Value::undefined());
            if (std::size_t const first_line_end = where.find('\n'); first_line_end != std::string::npos) {
                where = where.substr(first_line_end);
                for (std::size_t here = where.find("\n    at "); here != std::string::npos; here = where.find("\n    at ", here))
                    where.replace(here, 8, "  <- ");
                std::cerr << "compiled #" << number << " from" << where << "\n";
            }
            if (!directory.empty()) {
                std::error_code ignored;
                std::filesystem::create_directories(directory, ignored);
                std::ofstream(directory + "/" + std::to_string(number) + ".js", std::ios::binary) << js::utf8_from_utf16(body);
            }
        };
    }
}

dom::Document& Realm::document() { return *m_internals->document; }
net::Url const& Realm::url() const { return m_internals->url; }
net::Url const& Realm::base_url() const { return m_internals->base_url(); }
HostHooks& Realm::hooks() { return m_internals->hooks; }
js::Object* Realm::wrap(dom::Node& node) { return m_internals->wrap(node); }
js::Object* Realm::window() const { return m_internals->realm_record->intrinsics.global; }
std::string const& Realm::ready_state() const { return m_internals->ready_state; }
void Realm::Internals::fold_world_mutations()
{
    if (worlds.empty())
        return;
    for (std::unique_ptr<Realm> const& world : worlds) {
        Internals& theirs = world->internals();
        mutations += theirs.mutations - theirs.folded_mutations;
        style_mutations += theirs.style_mutations - theirs.folded_style_mutations;
    }
    for (std::unique_ptr<Realm> const& world : worlds) {
        Internals& theirs = world->internals();
        theirs.mutations = theirs.folded_mutations = mutations;
        theirs.style_mutations = theirs.folded_style_mutations = style_mutations;
    }
}

std::uint64_t Realm::mutation_count() const
{
    Internals& document_realm = m_internals->main_world();
    document_realm.fold_world_mutations();
    return document_realm.mutations;
}
net::Url const& Realm::origin_url() const { return m_internals->origin_url; }

std::uint64_t Realm::tree_mutation_count() const
{
    m_internals->main_world().fold_world_mutations();
    std::uint64_t count = m_internals->main_world().mutations;
    for (ChildFrame const& listed : m_internals->child_frames)
        count += listed.realm->tree_mutation_count();
    return count;
}
std::uint64_t Realm::style_mutation_count() const
{
    Internals& document_realm = m_internals->main_world();
    document_realm.fold_world_mutations();
    return document_realm.style_mutations;
}
void Realm::note_mutation() { ++m_internals->mutations; }
std::string Realm::origin_text() const { return (m_internals->sandbox_flags & sandboxing::origin) ? "null" : m_internals->origin_url.serialize_origin(); }

std::string Realm::referrer_to(net::Url const& target, dom::Element const* link) const
{
    LinkManner const manner = link ? link_manner(*link, {}) : LinkManner {};
    return manner.noreferrer ? std::string() : referrer_for(*m_internals, target, manner.referrer_policy);
}

std::vector<VideoFrame> Realm::video_frames()
{
    std::vector<VideoFrame> frames = media_video_frames(*m_internals);
    std::vector<VideoFrame> canvases = canvas_frames(*m_internals);
    frames.insert(frames.end(), canvases.begin(), canvases.end());
    return frames;
}

void Realm::resource_settled(dom::Element const& element, bool available)
{
    Internals& in = *m_internals;
    if (in.ended || in.document == nullptr || &element.root() != in.document)
        return;
    // The element's wrapper is held until the task runs, so an element a
    // script let go of still hears how its resource went.
    js::Heap::NoCollect const guard(in.interpreter.heap());
    auto held = std::make_shared<js::Persistent>(in.interpreter.heap(), js::Value::object(in.wrap(const_cast<dom::Element&>(element))));
    in.post_task([&in, held, type = std::string(available ? "load" : "error")] {
        Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        EventObject* event = in.new_event("Event", type, false, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        in.dispatch(*event, held->value().as_object());
        settle_image_decodes(in, held->value(), type == "load");
    });
}
void Realm::pictures_came() { m_internals->load_settled(); }
bool Realm::load_waits() const { return m_internals->load_owed; }
std::size_t Realm::settle_video(double timeout_ms) { return media_settle_video(*m_internals, timeout_ms); }

std::optional<MediaStatus> Realm::media_status(dom::Element const& element)
{
    Internals& in = *m_internals;
    if (in.ended || in.document == nullptr)
        return std::nullopt;
    Internals::Entry const entry(in);
    return bindings::media_status(in, element);
}

void Realm::media_action(dom::Element const& element, MediaAction action, double value)
{
    Internals& in = *m_internals;
    if (in.ended || in.document == nullptr)
        return;
    Internals::Entry const entry(in);
    bindings::media_action(in, element, action, value);
}
void Realm::exit_fullscreen() { bindings::exit_fullscreen(*m_internals, std::nullopt); }
ScriptStats const& Realm::stats() const { return m_internals->stats; }

js::Value Realm::wrap_or_null(dom::Node* node)
{
    return node ? js::Value::object(wrap(*node)) : js::Value::null();
}

dom::Node* Realm::node_of(js::Value const& value) const
{
    NodeWrapper* wrapper = m_internals->wrapper_of(value);
    return wrapper ? &wrapper->node() : nullptr;
}

void Realm::run_script(dom::Element& script, html::TreeBuilder& builder)
{
    Internals& in = *m_internals;
    in.tell_document_start();
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    html::TreeBuilder* const previous = in.active_parser;
    in.active_parser = &builder;
    // What the parser has put in the tree since the last script ran is a
    // change to it like any other: a style or a box read before is stale.
    note_mutation();
    in.prepare_script(script, true);
    in.active_parser = previous;
}

void Realm::parse_document(std::string_view bytes, std::string_view content_type, bool scripting)
{
    Internals& in = *m_internals;
    in.document_content_type = content_type.empty() ? std::string("text/html") : mime_essence(content_type);
    in.document->xml = xml::is_xml_type(in.document_content_type);
    xml::parse_document_of_type(*in.document, bytes, content_type, scripting ? this : nullptr, html::encoding_hints_of(in.url));
}

void Realm::run_script(dom::Element& script)
{
    Internals& in = *m_internals;
    in.tell_document_start();
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    html::TreeBuilder* const previous = in.active_parser;
    in.active_parser = nullptr;
    note_mutation();
    in.prepare_script(script, true);
    in.active_parser = previous;
}

void Realm::Internals::run_inserted_script(dom::Element& script, Internals& inserter)
{
    HostEntry const host(agent);
    js::Interpreter::RealmScope const inside(interpreter, realm_record);
    prepare_script(script, false, &inserter == this ? nullptr : &inserter);
}

void Realm::install_automation(AutomationCommand command)
{
    Internals& in = *m_internals;
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::RealmScope const inside(interpreter, in.realm_record);
    js::Heap::NoCollect const guard(interpreter.heap());
    js::DefinedMethod const defined = define_operation(interpreter, *interpreter.global(), "__sashfold_automation", 1,
        [command = std::move(command)](js::Interpreter& interp, js::Value const&, Args args) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
            if (!name)
                return std::nullopt;
            dom::Node* node = internals.realm.node_of(js::argument(args, 1));
            std::string argument;
            if (args.size() > 2 && !args[2].is_nullish()) {
                std::optional<std::string> text = internals.to_utf8(args[2]);
                if (!text)
                    return std::nullopt;
                argument = std::move(*text);
            }
            std::optional<std::string> const answer = command(*name, node, argument);
            if (!answer)
                return js::Value::null();
            return js::Value::string(interp.string(*answer));
        });
    (void)defined;
}

js::Outcome Realm::run(std::string_view utf8_source, std::string name)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    // The script's value is held past the end of the entry, where the
    // microtasks it queued run: one of them may allocate — a slotchange
    // event, an observer's records — and a collection then must not take
    // the value its caller is about to read.
    js::Interpreter::Roots const roots(in.interpreter);
    Internals::Entry const entry(in);
    js::Outcome outcome = in.interpreter.run_script(utf8_source, name);
    in.interpreter.root(outcome.value);
    if (!outcome.ok) {
        if (in.interpreter.out_of_memory()) {
            // Said once for the page, where the entry ends.
        } else if (outcome.parse_failed && in.worker != nullptr && in.worker_starting) {
            // A worker's own script that does not parse: its owner hears of
            // it as a failure to start (WorkerRuntime::start), not an ErrorEvent.
        } else if (in.interpreter.terminated()) {
            in.console("error", "script stopped: " + name);
        } else {
            in.report_uncaught(outcome.value, name);
        }
    }
    return outcome;
}

std::pair<bool, std::string> Realm::run_console_line(std::string_view utf8_source)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::Roots const roots(in.interpreter);
    Internals::Entry const entry(in);
    js::Outcome const outcome = in.interpreter.run_script(utf8_source, "console");
    in.interpreter.root(outcome.value);
    return { outcome.ok, in.interpreter.describe(outcome.value) };
}

std::string Realm::css_text(std::vector<css::ComponentValue> const& values) { return css_values_text(values); }

std::optional<std::string> Realm::run_module(std::string_view utf8_source, std::string const& name)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    return in.run_top_level_module(utf8_source, name);
}

namespace {

void collect_frames(dom::Node const& node, std::vector<dom::Element*>& out)
{
    // A host's shadow tree comes before its children, as in the
    // shadow-including tree order.
    if (node.is_element()) {
        if (dom::ShadowRoot const* const shadow = static_cast<dom::Element const&>(node).shadow_root())
            collect_frames(*shadow, out);
    }
    for (dom::Node* const child : node.children()) {
        if (child->is_element() && is_navigable_container(*static_cast<dom::Element*>(child)))
            out.push_back(static_cast<dom::Element*>(child));
        collect_frames(*child, out);
    }
}

// The javascript: URL a frame's src names, when its iframe has no srcdoc to
// show instead (HTML §4.8.5, "process the iframe attributes").
std::optional<net::Url> javascript_src(dom::Element const& iframe, net::Url const& base)
{
    if (container_srcdoc(iframe))
        return std::nullopt;
    dom::Attr const* const src = iframe.find_attribute("src");
    std::optional<net::Url> url = src ? net::parse_url(src->value, &base) : std::nullopt;
    if (!url || url->scheme != "javascript")
        return std::nullopt;
    return url;
}

}

void Realm::Internals::judge_source(dom::Element const& iframe)
{
    Internals& page = main_world();
    page.sources_judged.erase(&iframe);
    if (&page == this || &iframe.document() != document)
        return;
    if (std::optional<net::Url> const script = javascript_src(iframe, page.base_url()))
        page.sources_judged[&iframe] = hooks.policy ? page.inline_refused(net::InlineKind::Script, {}, script->serialize()) : javascript_url_refused(*script);
}

bool Realm::Internals::source_refused(dom::Element const& iframe, net::Url const& script)
{
    if (auto const judged = sources_judged.find(&iframe); judged != sources_judged.end())
        return judged->second;
    return inline_refused(net::InlineKind::Script, {}, script.serialize());
}

namespace {

// The navigation a javascript: src makes as the page's parse ends: the page's,
// and the iframe's initial insertion.
FrameNavigation parsed_javascript_navigation(Realm::Internals& in)
{
    FrameNavigation navigation;
    navigation.initiator_origin = in.origin_url;
    navigation.initiator_opaque_origin = document_origin(in).opaque_id;
    navigation.initial_insertion = true;
    return navigation;
}

} // namespace

void Realm::document_parsed()
{
    Internals& in = *m_internals;
    in.tell_document_start();
    Internals::HostEntry const host(in.agent);
    // What the host does in this document's name happens in its realm, even
    // when a page's realm opens a frame's document from inside its own.
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    in.active_parser = nullptr;
    // What was parsed after the last script stands in no measurement yet.
    note_mutation();
    // (A parse that was stopped ends there, and nothing is told of a load.)
    if (in.parser_aborted) {
        in.ready_state = "complete";
        in.load_stopped = true;
        return;
    }
    in.ready_state = "interactive";
    in.navigation_timing.dom_interactive = in.now() - in.time_origin;
    dispatch_event(in.document, "readystatechange");
    // The deferred scripts, in order; each was fetched when the parser met
    // it, a module's graph with it.
    std::vector<Internals::PendingScript> deferred = std::move(in.deferred_scripts);
    in.deferred_scripts.clear();
    for (Internals::PendingScript& pending : deferred) {
        if (pending.module != nullptr)
            in.execute_module(*pending.element, *pending.module, pending.name);
        else
            in.execute_script(*pending.element, pending.source, pending.name);
    }
    // A frame's document is scrolled to its fragment once parsed (HTML
    // §7.4.6.3): its indicated element becomes its target. A page's own is
    // the host's to do, with the scrolling.
    if (in.parent_realm != nullptr || in.hooks.scrolls_itself)
        in.indicate_fragment();
    in.navigation_timing.dom_content_loaded_start = in.now() - in.time_origin;
    dispatch_event(in.document, "DOMContentLoaded", EventInit { true, false, false });
    in.navigation_timing.dom_content_loaded_end = in.now() - in.time_origin;
    if (in.hooks.content_loaded)
        in.hooks.content_loaded();
    // A page's load waits on its frames' documents, so every iframe the
    // parse left in the tree has fired its load event, in tree order, by the
    // time the window fires its own. A frame's document the host answers for
    // is parsed and loaded in a realm of its own first.
    // So have the frames a load handler of one of those puts in the page, and
    // what they put there in their turn, so many times over.
    std::unordered_set<dom::Element const*> seen;
    for (int round = 0; round < 20; ++round) {
        std::vector<dom::Element*> frames;
        collect_frames(*in.document, frames);
        std::erase_if(frames, [&seen](dom::Element const* frame) { return !seen.insert(frame).second; });
        if (frames.empty())
            break;
        for (dom::Element* const frame : frames) {
            // An object or an embed decides what it represents here, for the
            // parse inserted it and its load is owed before the page's: in tree
            // order, so that an object's fallback is settled before the elements
            // inside it decide. An update a script queued meanwhile is run now in
            // its place.
            if (ContainerKind const kind = container_kind(*frame); kind == ContainerKind::Object || kind == ContainerKind::Embed) {
                bool const queued = in.embedder_updates.erase(frame) > 0;
                if (queued || !in.embedder_states.contains(frame))
                    in.update_embedder(*frame);
                continue;
            }
            auto const listed = std::find_if(in.child_frames.begin(), in.child_frames.end(),
                [frame](ChildFrame const& child) { return child.container == frame; });
            bool const opened = listed != in.child_frames.end();
            // One that loads lazily is no part of this document's load.
            if (loads_lazily(*frame) && (!opened || listed->awaiting_navigation || javascript_src(*frame, in.base_url()))) {
                if (!opened && in.open_blank_frame(*frame))
                    continue;
                FrameNavigation navigation;
                navigation.initial_insertion = true;
                if (in.frame_navigations.contains(frame))
                    continue;
                if (!in.near_view(*frame) && in.wait_lazily(*frame, navigation))
                    continue;
                in.lazy_frames.erase(frame);
            }
            if (opened && !listed->awaiting_navigation) {
                // An about:blank frame, opened and loaded as it was inserted; or
                // the initial about:blank document of one whose src is a
                // javascript: URL, which runs now, before the page's load, unless
                // a script has asked for a navigation of the frame since.
                if (!listed->opened_by_script && !in.frame_navigations.contains(frame)) {
                    if (std::optional<net::Url> const script = javascript_src(*frame, in.base_url());
                        script && !in.source_refused(*frame, *script))
                        in.run_javascript_url(*frame, *script, parsed_javascript_navigation(in));
                }
                continue;
            }
            // The initial about:blank document a src or srcdoc stood in for gives
            // way to what the attributes name now. What a script asked of the
            // frame meanwhile is done here: a src it set to a javascript: URL runs
            // in the initial about:blank document, before the page's load, as a
            // parsed one does.
            in.frame_navigations.erase(frame);
            if (std::optional<net::Url> const script = javascript_src(*frame, in.base_url())) {
                if (opened) {
                    listed->awaiting_navigation = false;
                    listed->source = frame_source(*frame, in.base_url());
                } else {
                    in.open_blank_frame(*frame);
                }
                if (!in.source_refused(*frame, *script))
                    in.run_javascript_url(*frame, *script, parsed_javascript_navigation(in));
                continue;
            }
            if (!opened)
                in.open_blank_frame(*frame);
            if (in.resume_frame(*frame) || !frame->is_connected())
                continue;
            Realm* const there = in.realm.frame_realm(*frame);
            if (there != nullptr && in.navigables[frame].history && frame_source(*frame, in.base_url()).empty())
                continue; // a blank one, loaded as it was opened
            // Not at an iframe its own document's load took out of the tree.
            if (in.open_frame(*frame, there != nullptr ? there->tree_mutation_count() + 1 : 0) && frame->is_connected())
                in.fire_frame_load(*frame);
        }
    }
    // The window's load waits for the scripts that scripts inserted.
    in.run_inserted_scripts();
    settle_media_choices(in);
    load_parsed_images(in);
    in.load_owed = true;
    if (!in.load_held())
        in.finish_load();
}

bool Realm::Internals::load_held() const
{
    auto const counts = [](dom::Element const& container) { return !loads_lazily(container); };
    return load_holds > 0 || std::ranges::any_of(frame_navigations, [&](auto const& pending) { return counts(*pending.first) && !loads_let_go.contains(pending.first); })
        || std::ranges::any_of(agent.planned_submissions, [this](auto const& planned) { return planned.first.second == this; })
        || (holder != nullptr && holder->frame_navigations.contains(frame_element))
        || (hooks.pictures_awaited && hooks.pictures_awaited())
        || std::ranges::any_of(child_frames, [&](ChildFrame const& child) { return child.realm && child.realm->internals().load_owed && counts(*child.container); });
}

void Realm::Internals::load_settled()
{
    if (!load_owed || load_check_queued || load_held())
        return;
    load_check_queued = true;
    post_task([this] {
        load_check_queued = false;
        if (!load_owed || load_held() || ended || discarded)
            return;
        finish_load();
        Internals* const above = holder;
        if (above == nullptr || ended || discarded || above->realm.frame_realm(*frame_element) != &realm || !frame_element->is_connected())
            return;
        above->fire_frame_load(*frame_element);
        above->load_settled();
    });
}

void Realm::Internals::stop_loading()
{
    if (active_parser) {
        parser_aborted = true;
        active_parser->abort();
    }
    if (holder != nullptr)
        holder->frame_navigations.erase(frame_element);
    frame_navigations.clear();
    for (std::size_t i = 0; i < child_frames.size(); ++i) {
        if (child_frames[i].realm)
            child_frames[i].realm->internals().stop_loading();
    }
    load_holds = 0;
    ++load_generation;
    load_stopped = load_stopped || (load_owed && !load_over);
    load_settled();
}

void Realm::Internals::finish_load()
{
    Internals& in = *this;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    auto const dispatch_event = [&in](dom::Node* target, std::string_view type, EventInit init = {}) { in.realm.dispatch_event(target, type, init); };
    in.load_owed = false;
    in.ready_state = "complete";
    dispatch_event(in.document, "readystatechange");
    in.navigation_timing.dom_complete = in.now() - in.time_origin;
    in.navigation_timing.load_start = in.navigation_timing.dom_complete;
    // The document's SMIL animations begin (SVG Animations §2.5: the
    // document begin is the load), so that a load listener already finds
    // their clocks running.
    smil_document_loaded(in);
    // Each outermost <svg> hears a load of its own (SVG 2 §5.1.2, as every
    // engine sends it: the event an <svg onload="…"> waits for), which
    // does not bubble.
    {
        std::vector<dom::Element*> roots;
        std::vector<dom::Node*> pending { in.document };
        while (!pending.empty()) {
            dom::Node* const node = pending.back();
            pending.pop_back();
            if (node->is_element() && static_cast<dom::Element*>(node)->is_svg("svg")) {
                roots.push_back(static_cast<dom::Element*>(node));
                continue; // an <svg> inside it is not outermost
            }
            std::vector<dom::Node*> const& children = node->children();
            for (auto child = children.rbegin(); child != children.rend(); ++child)
                pending.push_back(*child);
        }
        for (dom::Element* const root : roots) {
            if (in.interpreter.terminated())
                break;
            if (root->is_connected())
                dispatch_event(root, "load");
        }
    }
    if (in.load_stopped)
        return;
    if (std::exchange(in.scroll_owed, false) && in.history_place && in.history_place->scroll && in.hooks.scroll_to)
        in.hooks.scroll_to(*in.document, in.history_place->scroll->first, in.history_place->scroll->second);
    dispatch_event(nullptr, "load");
    in.navigation_timing.load_end = in.now() - in.time_origin;
    performance_navigation_done(in);
    dispatch_event(nullptr, "pageshow", EventInit { true, true, false });
    in.load_over = true;
    in.follow_refreshes();
}

namespace {

bool is_xml_mime_type(std::string_view essence);

// The documents a frame of this document is inside, the page first: the
// framing rules read the chain, and it goes ten frames deep, as the painter
// draws them; nullopt for a frame deeper than that.
std::optional<std::vector<FrameAncestor>> frame_ancestors(Realm::Internals const& in)
{
    std::vector<FrameAncestor> ancestors;
    if (in.is_desk)
        return ancestors;
    for (Realm::Internals const* up = &in; up != nullptr; up = up->parent_realm)
        ancestors.push_back(FrameAncestor { up->url.serialize(true), up->origin_url, up->realm.origin_text() == "null",
            (up->sandbox_flags & sandboxing::downloads) == 0 && (!up->hooks.policy || up->hooks.policy->sandbox_allows_downloads()) });
    if (ancestors.size() > 10)
        return std::nullopt;
    std::reverse(ancestors.begin(), ancestors.end());
    return ancestors;
}

} // namespace

bool frame_may_download(dom::Element const& iframe, std::vector<FrameAncestor> const& ancestors)
{
    dom::Attr const* const sandbox = container_kind(iframe) == ContainerKind::IFrame ? iframe.find_attribute("sandbox") : nullptr;
    if (sandbox && (parse_sandboxing_directive(sandbox->value) & sandboxing::downloads) != 0)
        return false;
    return !ancestors.empty() && std::ranges::all_of(ancestors, &FrameAncestor::downloads);
}

bool Realm::Internals::open_frame(dom::Element& iframe, std::uint64_t mutations_from, std::optional<net::Url> const& target,
    net::PostedForm const* post)
{
    std::optional<std::vector<FrameAncestor>> const chain = frame_ancestors(*this);
    if (!chain)
        return false;
    std::vector<FrameAncestor> const& ancestors = *chain;
    // Nothing to show at all — no src, an empty one, about:blank, or a
    // navigation to about:blank, the initial one included — is an about:blank
    // document (HTML §7.5.2), which is never fetched: empty, of this
    // document's origin, under this document's policy, as an srcdoc document
    // is. The host answers for everything else a frame shows.
    bool const blank = target ? target->scheme == "about" && target->serialize_path() == "blank"
                              : frame_source(iframe, base_url()).empty();
    std::optional<FrameDocument> answer;
    // A blob: URL is resolved in the blob URL store rather than fetched
    // (File API §8.4): the Blob's bytes and type, of the origin that made
    // the URL, under this document's frame-src and policy. One not in the
    // store, never made or revoked, is a network error; one a document the
    // frame is inside already shows is refused, as a page framing itself is.
    std::optional<net::Url> shown = target;
    if (!shown && !blank && !container_srcdoc(iframe)) {
        if (dom::Attr const* const src = iframe.find_attribute("src"))
            shown = net::parse_url(src->value, &base_url());
    }
    if (!arriving.referrer) {
        // Opened by its attributes: this document sends the reader there.
        dom::Attr const* const policy = iframe.find_attribute("referrerpolicy");
        arriving.referrer = referrer_for(*this, shown && !blank ? *shown : *net::parse_url("about:blank"), policy ? std::string_view(policy->value) : std::string_view());
    }
    // (Said to the host by the policy its requests go under.)
    struct NavigationReferrer {
        net::ContentSecurityPolicy* policy;
        ~NavigationReferrer()
        {
            if (policy)
                policy->set_navigation_referrer(std::nullopt);
        }
    } const said { hooks.policy };
    if (hooks.policy)
        hooks.policy->set_navigation_referrer(arriving.referrer);
    if (arriving.came) {
        answer = *arriving.came;
    } else if (arriving.place && arriving.place->document->made) {
        // Back at a document that was never fetched.
        answer = *arriving.place->document->made;
        answer->url = arriving.place->url;
    } else if (is_desk && !blank && shown && shown->scheme == "about") {
        // An about:srcdoc is no top-level window's to show: an error's page.
        answer = FrameDocument {};
        answer->content_type = "text/html";
        answer->url = *shown;
        answer->origin = *net::parse_url("about:blank");
    } else if (!blank && shown && shown->scheme == "blob") {
        std::string const address = shown->serialize(true);
        auto const entry = blob_for(*this, address);
        net::RequestGuard const guard = hooks.policy ? hooks.policy->guard(net::ResourceKind::Subdocument) : net::RequestGuard {};
        auto const named = std::count_if(ancestors.begin(), ancestors.end(),
            [&](FrameAncestor const& ancestor) { return ancestor.address == address; });
        if (entry && named < 2 && !(guard.refusal && guard.refusal(*shown, false))) {
            answer = FrameDocument {};
            answer->bytes = entry->bytes;
            answer->content_type = entry->type;
            answer->url = *shown;
            answer->origin = entry->origin;
            answer->opaque_origin = entry->opaque_origin;
            if (hooks.policy)
                answer->policy = *hooks.policy;
        }
    } else if (!blank && target && post) {
        if (hooks.posted_frame_document)
            answer = hooks.posted_frame_document(iframe, fallback_base_url(), hooks.policy, ancestors, *target, *post);
    } else if (!blank && hooks.frame_document) {
        // The host names the frame's src against this document and asks for
        // it in this document's name — which, for an about:blank or srcdoc
        // document, is the document that made it.
        answer = hooks.frame_document(iframe, fallback_base_url(), hooks.policy, ancestors, target);
    }
    // Another site's, which the host's window has kept for a page of its
    // own: the frame shows a stand-in here, an empty document of an origin of
    // its own, and the two windows reach each other over a link. The frame's
    // load is the other page's: owed until the host says it has come.
    if (answer && answer->handed != 0) {
        std::uint64_t const kept = answer->handed;
        FrameDocument stand_in;
        stand_in.content_type = "text/html";
        stand_in.url = *net::parse_url("about:blank");
        stand_in.origin = *net::parse_url("about:blank");
        std::string source = target ? "url:" + target->serialize() : frame_source(iframe, base_url());
        open_frame_document(iframe, std::move(stand_in), std::move(source), mutations_from, false);
        // (After the stand-in is there: opening a document ends what was on
        // its way to the frame. Its own load waits for this.)
        frame_navigations[&iframe] = agent.next_sequence++;
        std::shared_ptr<OpenerLink> const link = make_opener_link();
        link->framed = true;
        bool placed = false;
        for (ChildFrame& listed : child_frames) {
            if (listed.container == &iframe) {
                listed.away.link = link;
                placed = true;
            }
        }
        if (!placed) {
            frame_navigations.erase(&iframe);
            return false;
        }
        link->attach(OpenerLink::opener_side, *this);
        opener_link_side_is(*link, true, true);
        if (hooks.frame_went)
            hooks.frame_went(iframe, kept, ancestors, link);
        return false;
    }
    // One still on its way leaves it there until it comes, unless the frame
    // goes elsewhere or is stopped first.
    bool const late = answer && answer->late_by > 0;
    if (late) {
        double const wait = std::exchange(answer->late_by, 0);
        std::uint64_t const number = agent.next_sequence++;
        frame_navigations[&iframe] = number;
        auto arrival = std::make_shared<FrameArrival>(std::move(arriving));
        arrival->came = std::make_shared<FrameDocument const>(std::move(*answer));
        std::shared_ptr<net::PostedForm const> const form = post ? std::make_shared<net::PostedForm const>(*post) : nullptr;
        js::Interpreter::Roots const roots(interpreter);
        js::ClosureFunction* const comes = interpreter.new_closure("", 0, {},
            [this, &iframe, number, mutations_from, target, arrival, form](js::Interpreter&, js::ClosureFunction&, js::Value const&, Args) -> Native {
                auto const pending = frame_navigations.find(&iframe);
                if (pending == frame_navigations.end() || pending->second != number)
                    return js::Value::undefined();
                frame_navigations.erase(pending);
                arriving = std::move(*arrival);
                if (open_frame(iframe, mutations_from, target, form.get()) && iframe.is_connected())
                    fire_frame_load(iframe);
                load_settled();
                return js::Value::undefined();
            });
        interpreter.root(js::Value::object(comes));
        if (std::isfinite(wait))
            schedule_native(*this, wait, js::Value::object(comes));
    }
    // An answer with nothing to show leaves the frame's document where it is.
    if (late || (answer && (answer->status == 204 || answer->status == 205))) {
        arriving = {};
        if (realm.frame_realm(iframe) == nullptr) {
            arriving.initial_blank = true;
            open_frame(iframe, 0, *net::parse_url("about:blank"));
            for (ChildFrame& listed : child_frames) {
                if (listed.container == &iframe)
                    listed.initial_blank = true;
            }
        }
        return false;
    }
    if (!answer) {
        answer = FrameDocument {};
        answer->content_type = "text/html";
        if (blank) {
            answer->url = target ? *target : *net::parse_url("about:blank");
            answer->origin = origin_url;
            answer->srcdoc = true;
            if (hooks.policy)
                answer->policy = *hooks.policy;
        } else {
            // Something to show that the host could not — a failed fetch, a
            // document that refuses to be framed, a refused frame-src — is an
            // error document, as HTML makes "a document for inline content
            // that doesn't have a DOM" of a network error: empty, at the URL
            // asked for, of a new opaque origin, so the frame keeps a window
            // that no other document reaches into.
            std::optional<net::Url> asked = target;
            if (!asked) {
                dom::Attr const* const src = container_srcdoc(iframe) ? nullptr : iframe.find_attribute("src");
                asked = src ? net::parse_url(src->value, &base_url()) : net::parse_url("about:srcdoc");
            }
            answer->url = asked ? *asked : *net::parse_url("about:blank");
            answer->origin = *net::parse_url("about:blank");
        }
    }
    // An srcdoc or about:blank document's origin is this document's, the very
    // same one where it is opaque.
    if (answer->srcdoc && !(arriving.place && arriving.place->document->made))
        answer->opaque_origin = document_origin(*this).opaque_id;
    open_frame_document(iframe, std::move(*answer), target ? "url:" + target->serialize() : frame_source(iframe, base_url()), mutations_from, false);
    return true;
}

void Realm::Internals::open_place(dom::Element& container, std::shared_ptr<HistoryPlace> const& place)
{
    Realm* const there = realm.frame_realm(container);
    std::uint64_t const mutations_from = there ? there->tree_mutation_count() + 1 : 0;
    frame_navigations.erase(&container);
    arriving = {};
    arriving.place = place;
    if (open_frame(container, mutations_from, place->url, place->document->post.get()) && container.is_connected())
        fire_frame_load(container);
}

bool Realm::Internals::resume_frame(dom::Element& container)
{
    auto const found = navigables.find(&container);
    if (found == navigables.end() || !found->second.resume)
        return false;
    std::shared_ptr<HistoryPlace> const place = std::exchange(found->second.resume, nullptr);
    open_place(container, place);
    return true;
}

namespace {

// A frame's geometry as its hooks hold it: the oracle over its document, the
// realm once it is made, and where its container is — the realm of the
// document the container is in, and the container itself.
struct FrameGeometry {
    Realm::Internals* parent = nullptr;
    dom::Element* container = nullptr;
    Realm* realm = nullptr;
    LayoutOracle* oracle = nullptr;
    std::unique_ptr<LayoutOracle> made; // until the frame's record takes it
};

// The container's content box as its document lays it out, in CSS px: what
// the frame's document is laid out in, and its window's innerWidth and
// innerHeight. 300 by 150 where nothing lays the container out.
void refresh_frame_viewport(FrameGeometry& geometry)
{
    HostHooks& outer = geometry.parent->hooks;
    float width = 300;
    float height = 150;
    if (geometry.realm != nullptr && geometry.realm->internals().auxiliary) {
        width = geometry.realm->internals().auxiliary->width;
        height = geometry.realm->internals().auxiliary->height;
    } else if (outer.layout_box) {
        if (std::optional<LayoutBox> const box = outer.layout_box(*geometry.container)) {
            width = box->width;
            height = box->height;
            css::ComputedStyle const* const style = outer.computed_style ? outer.computed_style(*geometry.container) : nullptr;
            if (style != nullptr) {
                // The style's lengths are the engine's px; the box is CSS px.
                float const scale = outer.device_scale > 0 ? outer.device_scale : 1.0f;
                auto const px = [](css::LengthPercent const& length) {
                    return length.kind == css::LengthPercent::Kind::Px ? length.value : 0.0f;
                };
                width -= (style->border_left.width + style->border_right.width + px(style->padding_left) + px(style->padding_right)) / scale;
                height -= (style->border_top.width + style->border_bottom.width + px(style->padding_top) + px(style->padding_bottom)) / scale;
            }
        }
    }
    width = std::max(0.0f, width);
    height = std::max(0.0f, height);
    geometry.oracle->set_viewport(width, height);
    if (geometry.realm != nullptr) {
        geometry.realm->hooks().viewport_width = width;
        geometry.realm->hooks().viewport_height = height;
    }
}

// Makes a frame's geometry and puts its answers on the hooks its realm will
// be made with. Its sheets come the way the frame's other requests do, under
// the frame's own policy.
std::shared_ptr<FrameGeometry> frame_geometry(Realm::Internals& parent, dom::Element& container, dom::Document& document,
    net::Url const& url, HostHooks& frame_hooks)
{
    auto geometry = std::make_shared<FrameGeometry>();
    geometry->parent = &parent;
    geometry->container = &container;
    // A sheet under the policy's say on stylesheets, a font under its say on
    // fonts.
    auto const fetch_as = [geometry](net::ResourceKind kind, char const* destination) -> css::SheetFetcher {
        return [geometry, kind, destination](net::Url const& target, std::string_view nonce) -> std::optional<css::FetchedSheet> {
            if (geometry->realm == nullptr || !geometry->realm->hooks().fetch_resource)
                return std::nullopt;
            HostHooks& own = geometry->realm->hooks();
            net::ResourceRequest request;
            request.destination = destination;
            net::RequestGuard const guard = own.policy ? own.policy->guard(kind, std::string(nonce)) : net::RequestGuard {};
            net::FetchResult const result = own.fetch_resource(target, request, guard);
            if (!result.response || result.response->status != 200)
                return std::nullopt;
            std::string const* const type = net::find_header(result.response->headers, "Content-Type");
            return css::FetchedSheet { result.response->body, type ? *type : std::string() };
        };
    };
    // Laid out in CSS px, which is what the hooks answer in.
    geometry->made = std::make_unique<LayoutOracle>(document, url, fetch_as(net::ResourceKind::Stylesheet, "style"),
        css::MediaContext { 300, 150, 1 }, fetch_as(net::ResourceKind::Font, "font"));
    geometry->oracle = geometry->made.get();
    geometry->oracle->keep_page_fonts(true);
    frame_hooks.layout_box = [geometry](dom::Element const& element) {
        refresh_frame_viewport(*geometry);
        return geometry->oracle->box(element);
    };
    frame_hooks.computed_style = [geometry](dom::Element const& element) {
        refresh_frame_viewport(*geometry);
        return geometry->oracle->style(element);
    };
    frame_hooks.computed_pseudo_style = [geometry](dom::Element const& element, std::string_view pseudo) {
        refresh_frame_viewport(*geometry);
        return geometry->oracle->pseudo_style(element, pseudo);
    };
    frame_hooks.layout_pseudo_box = [geometry](dom::Element const& element, std::string_view pseudo) {
        refresh_frame_viewport(*geometry);
        return geometry->oracle->pseudo_box(element, pseudo);
    };
    frame_hooks.element_from_point = [geometry](float x, float y) {
        refresh_frame_viewport(*geometry);
        return geometry->oracle->element_at(x, y);
    };
    frame_hooks.caret_from_point = [geometry](float x, float y) {
        refresh_frame_viewport(*geometry);
        return geometry->oracle->caret_at(x, y);
    };
    // A frame's canvas text is shaped in the frame's fonts, inside whatever
    // turn-taking the page's own text keeps.
    frame_hooks.with_fonts = [geometry, outer = parent.hooks.with_fonts](std::function<void()> const& use) {
        std::function<void()> const inner = [&geometry, &use] { geometry->oracle->with_fonts(use); };
        if (outer)
            outer(inner);
        else
            inner();
    };
    frame_hooks.refresh_viewport = [geometry] { refresh_frame_viewport(*geometry); };
    // Scrolled by its own layout, where the page's host draws nothing.
    if (parent.hooks.scrolls_itself) {
        HostHooks own;
        geometry->oracle->install(own);
        frame_hooks.scrolls_itself = true;
        frame_hooks.scroll_position = [geometry, inner = std::move(own.scroll_position)](dom::Document const& asked) {
            refresh_frame_viewport(*geometry);
            return inner(asked);
        };
        frame_hooks.scroll_to = [geometry, inner = std::move(own.scroll_to)](dom::Document const& asked, int x, int y) {
            refresh_frame_viewport(*geometry);
            inner(asked, x, y);
        };
        frame_hooks.element_scroll = std::move(own.element_scroll);
        frame_hooks.scroll_element = std::move(own.scroll_element);
        frame_hooks.follows_page = std::move(own.follows_page);
        frame_hooks.snap_container = std::move(own.snap_container);
        frame_hooks.snapping_scrollers = std::move(own.snapping_scrollers);
    }
    return geometry;
}

} // namespace

namespace {

thread_local dom::Element const* t_asking_frame = nullptr;

// The frame a fetch is asked for from here to the end of the block. A
// frame inside a frame asks through its parent's hooks: the innermost one
// that asks is the one that is asking.
class FrameAsking {
public:
    explicit FrameAsking(dom::Element const* container)
        : m_set(t_asking_frame == nullptr)
    {
        if (m_set)
            t_asking_frame = container;
    }
    ~FrameAsking()
    {
        if (m_set)
            t_asking_frame = nullptr;
    }
    FrameAsking(FrameAsking const&) = delete;
    FrameAsking& operator=(FrameAsking const&) = delete;

private:
    bool m_set;
};

}

dom::Element const* asking_frame()
{
    return t_asking_frame;
}

void Realm::Internals::tell_frame(Realm& frame, dom::Element const& container, FramePoint point)
{
    if (point != FramePoint::Gone && frames_awaiting.contains(&container))
        return;
    Internals* top = this;
    while (top->parent_realm)
        top = top->parent_realm;
    if (top->hooks.frame_point)
        top->hooks.frame_point(frame, container, point);
    if (point != FramePoint::Start || realm.frame_realm(container) != &frame)
        return;
    // A window of the frame that one of this document's worlds holds goes on
    // to the frame's new document with the page's own.
    auto const navigable = navigables.find(&container);
    if (navigable == navigables.end())
        return;
    std::vector<std::string> names;
    for (auto const& [name, proxy] : navigable->second.world_proxies)
        names.push_back(name);
    for (std::string const& name : names) {
        if (Realm* const holding = realm.existing_world(name))
            frame.internals().in_world_of(holding->internals());
    }
}

namespace {

std::string markup_escaped(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char const c : text) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else
            out += c;
    }
    return out;
}

// The page a frame shows something that is no markup in (HTML §7.5.4–7.5.6):
// text as it is, in a <pre>; a picture, a film or a sound as itself. Nothing
// for a type that is not shown.
std::string page_around(FrameDocument const& answer, std::string const& essence)
{
    if (essence.starts_with("text/") || essence == "application/json" || essence.ends_with("+json") || essence == "application/javascript"
        || essence == "application/ecmascript" || essence == "application/x-javascript") {
        std::string_view const bytes(reinterpret_cast<char const*>(answer.bytes.data()), answer.bytes.size());
        // Its encoding: the byte order mark's, the header's, or UTF-8 when it
        // is that and what it looks like when it is not.
        html::EncodingHints hints = html::encoding_hints_of(answer.url);
        hints.web = false;
        hints.charset = html::charset_of(answer.content_type).value_or("");
        std::string const text = to_utf8(html::decode_document_bytes(bytes, hints));
        // (The parser drops a line break right after <pre>: this one.)
        return "<html><head><meta name=\"color-scheme\" content=\"light dark\"></head><body>"
               "<pre style=\"word-wrap: break-word; white-space: pre-wrap;\">\n"
            + markup_escaped(text) + "</pre></body></html>";
    }
    std::string const address = markup_escaped(answer.url.serialize());
    if (essence.starts_with("image/"))
        return "<html><head></head><body style=\"margin: 0px\"><img src=\"" + address + "\"></body></html>";
    if (essence.starts_with("video/") || essence.starts_with("audio/"))
        return "<html><head></head><body style=\"margin: 0px\"><video controls style=\"max-width: 100%; max-height: 100%\" src=\"" + address
            + "\"></video></body></html>";
    return {};
}

}

void Realm::Internals::open_frame_document(dom::Element& iframe, FrameDocument answer, std::string source, std::uint64_t mutations_from, bool initial_blank)
{
    FrameArrival arrival = std::exchange(arriving, {});
    // The document there is told it goes, unless it is the blank one the
    // frame began with.
    for (std::size_t i = 0; i < child_frames.size(); ++i) {
        if (child_frames[i].container != &iframe || child_frames[i].initial_blank || !child_frames[i].realm)
            continue;
        HostEntry const host(agent);
        child_frames[i].realm->internals().unload_document();
        if (!iframe.is_connected())
            return; // a listener took the frame away
        break;
    }
    arrival.url = answer.url;
    arrival.initial_blank = arrival.initial_blank || initial_blank;
    // (What a javascript: URL gave is not come back to: its address is.)
    if (answer.srcdoc && !arrival.place && answer.url.scheme == "about")
        arrival.made = std::make_shared<FrameDocument const>(answer);
    // A document that is not markup — a picture, text, JSON — is shown in a
    // page made for it, at its URL and of its origin.
    std::string const type = ascii_lower(answer.content_type);
    if (std::string const essence = mime_essence(type); !type.empty() && essence != "text/html" && !is_xml_mime_type(essence)) {
        std::string const page = page_around(answer, essence);
        answer.bytes.assign(page.begin(), page.end());
        answer.content_type = "text/html; charset=utf-8";
        answer.made_for_media = true;
    }
    // The sandboxing flags the frame navigates with: its iframe's sandbox
    // attribute as it stands now, with this document's own (HTML §7.1.5,
    // "determine the creation sandboxing flags"; only an iframe has an iframe
    // sandboxing flag set, so a frame has this document's alone). Without
    // allow-same-origin its document's origin is a new opaque one.
    std::uint32_t flags = sandbox_flags;
    if (auto const opened = navigables.find(&iframe); opened != navigables.end() && opened->second.auxiliary) {
        AuxiliaryWindow& window = *opened->second.auxiliary;
        flags = window.sandbox_flags;
        new_window = opened->second.auxiliary;
        // The name does not go with a window no one opened to another
        // origin's documents (HTML §7.4.6.1).
        if (Realm* const there = realm.frame_realm(iframe); there != nullptr && opened->second.opener == nullptr
            && !(answer.srcdoc && answer.url.scheme == "about")
            && !same_origin(document_origin(there->internals()), origin_of_url(answer.origin)))
            opened->second.target_name.clear();
    } else if (new_window) {
        flags = new_window->sandbox_flags;
    }
    if (dom::Attr const* const sandbox = container_kind(iframe) == ContainerKind::IFrame ? iframe.find_attribute("sandbox") : nullptr)
        flags |= parse_sandboxing_directive(sandbox->value);
    if (answer.policy) {
        for (std::string const& directive : answer.policy->sandbox_directives())
            flags |= parse_sandboxing_directive(directive);
    }
    if (flags & sandboxing::origin) {
        answer.origin = *net::parse_url("about:blank");
        answer.opaque_origin = 0;
    }
    // HTML's "create and initialize a Document object": a frame still on its
    // initial about:blank document keeps its window for a document same
    // origin-domain with that one — an srcdoc or about:blank one by having
    // this document's origin, domain included, a fetched one by having the
    // same origin where neither set a domain. Any other frame closes, keeping
    // its WindowProxy for the new window.
    bool activated_before = false;
    auto const existing = std::find_if(child_frames.begin(), child_frames.end(),
        [&iframe](ChildFrame const& listed) { return listed.container == &iframe; });
    if (existing != child_frames.end()) {
        bool const parents_origin = answer.srcdoc && answer.origin.serialize() == origin_url.serialize();
        OriginSnapshot const next { answer.origin.serialize_origin(), answer.origin.scheme, parents_origin ? domain.get() : std::nullopt,
            answer.opaque_origin };
        // (A window that scripts of the host's run in, in worlds of their
        // own, is not kept: those worlds are its old document's. Nor is one
        // in an extension's page: the frame's place among the extension's
        // parts is known by its document's address.)
        if (existing->initial_blank && existing->realm->internals().worlds.empty() && !existing->realm->internals().hooks.extension
            && same_origin_domain(snapshot_of(existing->realm->internals()), next)) {
            arriving = std::move(arrival);
            reuse_frame_window(*existing, std::move(answer), std::move(source), mutations_from, flags, type, initial_blank);
            return;
        }
        Internals& leaving = existing->realm->internals();
        activated_before = existing->realm->has_been_active() && same_origin(document_origin(leaving), origin_of_url(answer.origin))
            && !(flags & sandboxing::origin);
        close_frame(iframe, true);
    }
    ChildFrame opened;
    opened.container = &iframe;
    opened.source = std::move(source);
    opened.initial_blank = initial_blank;
    opened.policy = answer.policy ? std::make_unique<net::ContentSecurityPolicy>(std::move(*answer.policy))
                                  : std::make_unique<net::ContentSecurityPolicy>(answer.url);
    opened.document = std::make_unique<dom::Document>();
    // What the frame's realm asks its host for goes where the page's requests
    // go; the boxes, controls and navigation of the page are not the frame's.
    HostHooks frame_hooks;
    // (Each asked with the frame it is asked for said: see asking_frame.)
    dom::Element const* const container = &iframe;
    if (hooks.fetch_script) {
        frame_hooks.fetch_script = [inner = hooks.fetch_script, container](net::Url const& target, net::RequestGuard const& guard) {
            FrameAsking const asking(container);
            return inner(target, guard);
        };
    }
    frame_hooks.preflights = hooks.preflights;
    frame_hooks.background_on_this_thread = hooks.background_on_this_thread;
    if (hooks.fetch_in_background) {
        frame_hooks.fetch_in_background = [inner = hooks.fetch_in_background, container](net::Url const& target, net::ResourceRequest const& request,
                                              net::RequestGuard const& guard, std::function<void(net::FetchResult const&)> done) {
            FrameAsking const asking(container);
            return inner(target, request, guard, std::move(done));
        };
    }
    if (hooks.fetch_resource) {
        frame_hooks.fetch_resource = [inner = hooks.fetch_resource, container](net::Url const& target, net::ResourceRequest const& request,
                                         net::RequestGuard const& guard) {
            FrameAsking const asking(container);
            return inner(target, request, guard);
        };
    }
    if (hooks.prefetch_script) {
        frame_hooks.prefetch_script = [inner = hooks.prefetch_script, container](net::Url const& target) {
            FrameAsking const asking(container);
            inner(target);
        };
    }
    frame_hooks.policy = opened.policy.get();
    frame_hooks.now = hooks.now;
    frame_hooks.should_stop = hooks.should_stop;
    frame_hooks.cookie_get = hooks.cookie_get;
    frame_hooks.cookie_set = hooks.cookie_set;
    frame_hooks.console = hooks.console;
    frame_hooks.local_storage = hooks.local_storage;
    frame_hooks.session_storage = hooks.session_storage;
    frame_hooks.indexed_db = hooks.indexed_db;
    frame_hooks.file_storage = hooks.file_storage;
    frame_hooks.frame_document = hooks.frame_document;
    frame_hooks.posted_frame_document = hooks.posted_frame_document;
    frame_hooks.frame_went = hooks.frame_went;
    frame_hooks.image_decodes = hooks.image_decodes;
    frame_hooks.image_picture = hooks.image_picture;
    // Where the reader has scrolled the frame: the page's host answers for
    // any of its documents (what a frame's intersection observers measure).
    frame_hooks.scroll_position = hooks.scroll_position;
    frame_hooks.scroll_to = hooks.scroll_to;
    // Its sound goes where the page's does, and starts by what the reader
    // has said of the site.
    frame_hooks.open_audio = hooks.open_audio;
    frame_hooks.site_permission = hooks.site_permission;
    // What a frame may capture is the page's to be asked for: the reader is
    // shown the page's site, and the frame's policy has let it ask.
    frame_hooks.capture = hooks.capture;
    frame_hooks.ask_capture = hooks.ask_capture;
    frame_hooks.capture_salt = hooks.capture_salt;
    frame_hooks.permissions_policy = answer.permissions_policy;
    frame_hooks.trace = hooks.trace;
    frame_hooks.device_scale = hooks.device_scale;
    frame_hooks.user_agent = hooks.user_agent;
    // A worker a frame's document starts runs where the page's would.
    frame_hooks.worker_threads = hooks.worker_threads;
    frame_hooks.activated_before = activated_before;
    frame_hooks.storage_partition = hooks.storage_partition;
    frame_hooks.worker_fetch = hooks.worker_fetch;
    frame_hooks.worker_websocket = hooks.worker_websocket;
    Internals const* top = this;
    while (top->parent_realm)
        top = top->parent_realm;
    if (top->hooks.dress_frame)
        top->hooks.dress_frame(frame_hooks, answer.url, answer.origin, iframe, *opened.document);
    // The frame's own geometry, and its viewport: its container's box.
    std::shared_ptr<FrameGeometry> const geometry = frame_geometry(*this, iframe, *opened.document, answer.url, frame_hooks);
    opened.geometry = std::move(geometry->made);
    opened.realm = std::make_unique<Realm>(*this, iframe, *opened.document, answer.url, std::move(frame_hooks));
    geometry->realm = opened.realm.get();
    opened.geometry->set_realm(opened.realm.get());
    opened.geometry->set_policy(opened.policy.get());
    opened.realm->internals().origin_url = answer.origin;
    opened.realm->internals().opaque_origin_id = answer.opaque_origin;
    opened.realm->internals().sandbox_flags = flags;
    attach_storage(opened.realm->internals());
    agent_cluster_of(opened.realm->internals());
    opened.realm->internals().note_ancestor_origins(arrival.container_policy);
    opened.realm->internals().document_content_type = type.empty() ? std::string("text/html") : mime_essence(type);
    opened.document->xml = is_xml_mime_type(opened.realm->internals().document_content_type);
    // An srcdoc or about:blank document has this document's origin itself,
    // and so the domain document.domain gives either of them; a sandbox has
    // already made a sandboxed one's origin its own.
    if (answer.srcdoc && answer.origin.serialize() == origin_url.serialize())
        opened.realm->internals().domain.share(domain);
    // The navigable the iframe's frame already has, when the frame goes on to
    // another document, and its WindowProxy with its name; a new one, with the
    // new realm's WindowProxy and the iframe's name, for a frame opened afresh.
    Internals& opened_internals = opened.realm->internals();
    auto const navigable = navigables.find(&iframe);
    if (navigable != navigables.end()) {
        navigable->second.window_proxy->stand_for(*opened_internals.realm_record);
        interpreter.set_global_this(*opened_internals.realm_record, navigable->second.window_proxy);
    } else {
        ChildNavigable& made = navigables[&iframe];
        made.window_proxy = static_cast<WindowProxyObject*>(opened_internals.realm_record->global_this);
        if (dom::Attr const* const frame_name = iframe.find_attribute("name"))
            made.target_name = frame_name->value;
        made.auxiliary = new_window;
        begin_frame_history(*this, iframe);
    }
    new_window.reset();
    opened_internals.referrer = arrival.referrer.value_or(std::string());
    if (!answer.refresh.empty())
        opened_internals.realm.refresh_after_load(answer.refresh);
    commit_frame_place(*this, iframe, opened_internals, arrival);
    // A reopened frame counts on from its predecessor, so no picture of the
    // old document stands for the new one.
    opened.realm->internals().mutations = mutations_from;
    Realm& opened_realm = *opened.realm;
    dom::Document& opened_document = *opened.document;
    // The page's host hears of the frame's document before its first
    // script runs, and again below once its tree is whole.
    opened_realm.internals().hooks.before_scripts = [this, frame = &opened_realm, container] { tell_frame(*frame, *container, FramePoint::Start); };
    opened_realm.internals().hooks.content_loaded = [this, frame = &opened_realm, container] { tell_frame(*frame, *container, FramePoint::Read); };
    trace("frame opened: " + (opened.source.empty() ? std::string("about:blank") : opened.source) + " in " + url.serialize(true));
    child_frames.push_back(std::move(opened));
    std::string_view const text(reinterpret_cast<char const*>(answer.bytes.data()), answer.bytes.size());
    // (A frame of the page's own origin is in the page's encoding if it does not say.)
    html::EncodingHints hints = html::encoding_hints_of(answer.url);
    if (answer.origin.serialize() == origin_url.serialize() && answer.opaque_origin == opaque_origin_id && document->encoding != "UTF-8")
        hints.parent = text_encoding_from_label(document->encoding);
    opened_document.mode_is_fixed = answer.made_for_media || (answer.srcdoc && answer.url.scheme == "about" && answer.url.serialize_path() == "srcdoc");
    if (answer.srcdoc)
        html::parse_document_into(opened_document, decode_utf8(text), &opened_realm);
    else
        xml::parse_document_of_type(opened_document, text, type, &opened_realm, hints);
    opened_realm.document_parsed();
    // (A script of the document's may have closed the frame it is in.)
    if (realm.frame_realm(iframe) == &opened_realm) {
        opened_realm.internals().tell_document_start();
        tell_frame(opened_realm, iframe, FramePoint::End);
    }
}

void Realm::Internals::reuse_frame_window(ChildFrame& frame, FrameDocument answer, std::string source, std::uint64_t mutations_from,
    std::uint32_t flags, std::string const& type, bool initial_blank)
{
    Realm& frame_realm = *frame.realm;
    Internals& window = frame_realm.internals();
    dom::Element const* const shown_in = frame.container;
    tell_frame(frame_realm, *shown_in, FramePoint::Gone);
    window.start_told = false;
    // The old document unloads: its child navigables are destroyed with it,
    // and what it asked of them is dropped (HTML §7.3.1, destroying a
    // document).
    std::vector<dom::Element const*> containers;
    for (ChildFrame const& listed : window.child_frames)
        containers.push_back(listed.container);
    for (dom::Element const* const container : containers)
        window.close_frame(*container);
    window.navigables.clear();
    window.frame_navigations.clear();
    window.lazy_frames.clear();
    window.embedder_states.clear();
    window.embedder_updates.clear();
    // Its timers are cleared, as the unloading document cleanup steps clear
    // the window's map of active timers, and its tasks removed, as destroying
    // it removes the tasks whose document it is. The navigation running now is
    // the parent's task, not the window's.
    std::erase_if(agent.timers, [&window](Timer const& timer) { return timer.owner == &window; });
    std::erase_if(agent.animation_frame_callbacks, [&window](Agent::AnimationFrameCallback const& callback) { return callback.owner == &window; });
    std::erase_if(agent.tasks, [&window](Task const& task) { return task.owner == &window; });
    terminate_workers(window);
    abort_websockets(window);
    end_credential_calls(window);
    end_media_streams(window);
    agent.blob_urls.document_gone(window.document);
    window.media_source_urls.clear();
    // The old document stays alive with the realm, so no wrapper into it, and
    // no element-keyed record of it, can dangle; so does its policy.
    window.extra_documents.push_back(std::move(frame.document));
    window.retired_policies.push_back(std::move(frame.policy));
    frame.policy = answer.policy ? std::make_unique<net::ContentSecurityPolicy>(std::move(*answer.policy))
                                 : std::make_unique<net::ContentSecurityPolicy>(answer.url);
    frame.document = std::make_unique<dom::Document>();
    window.hooks.policy = frame.policy.get();
    if (frame.geometry) {
        frame.geometry->retarget(*frame.document, answer.url);
        frame.geometry->set_policy(frame.policy.get());
    }
    // Everything the window holds for its document starts again with the new
    // one; what it holds for itself — its listeners, expandos, Location,
    // History, storages, name — stays. The domain is set before the parse,
    // which may set it.
    window.document = frame.document.get();
    // (What a window gives its document — the live states selectors read,
    // word of its first animation, which is what has its transitions and
    // animations run — it gives the new one too.)
    window.give_document_states();
    window.url = answer.url;
    window.origin_url = answer.origin;
    window.opaque_origin_id = answer.opaque_origin;
    attach_storage(window);
    // In this isolated page's cluster: a same-origin document with an embedder policy.
    bool const inherited = answer.srcdoc || answer.url.scheme == "data" || answer.url.scheme == "about";
    window.hooks.cross_origin_isolated = hooks.cross_origin_isolated
        && (inherited || answer.origin.serialize_origin() == origin_url.serialize_origin())
        && frame.policy->embedder_policy() != net::EmbedderPolicy::UnsafeNone;
    window.agent_cluster.clear();
    agent_cluster_of(window);
    window.note_ancestor_origins();
    window.same_objects.erase("ancestorOrigins");
    window.domain = OriginDomain {};
    if (answer.srcdoc && answer.origin.serialize() == origin_url.serialize())
        window.domain.share(domain);
    window.sandbox_flags = flags;
    window.document_content_type = type.empty() ? std::string("text/html") : mime_essence(type);
    window.document->xml = is_xml_mime_type(window.document_content_type);
    window.ready_state = "loading";
    window.active_parser = nullptr;
    window.scripted_parser.reset();
    window.parser_aborted = false;
    window.load_over = false;
    window.load_owed = false;
    window.load_check_queued = false;
    window.load_stopped = false;
    window.load_holds = 0;
    ++window.load_generation;
    window.current_script = nullptr;
    window.deferred_scripts.clear();
    window.inserted_scripts.clear();
    window.history_state = js::Value {};
    window.fallback_focus = nullptr;
    new_window.reset();
    window.referrer = arriving.referrer.value_or(std::string());
    window.refresh_declared = false;
    window.refresh_header.clear();
    if (!answer.refresh.empty())
        window.realm.refresh_after_load(answer.refresh);
    commit_frame_place(*this, *shown_in, window, std::exchange(arriving, {}));
    // A frame shown anew counts on from its predecessor, so no picture of the
    // old document stands for the new one.
    window.mutations = mutations_from;
    frame.source = std::move(source);
    frame.initial_blank = initial_blank;
    frame.awaiting_navigation = false;
    trace("frame reuses its window: " + (frame.source.empty() ? std::string("about:blank") : frame.source) + " in " + url.serialize(true));
    // A script of the new document may remove its own iframe, closing the
    // frame: nothing of `frame` is read from here on.
    dom::Document& new_document = *frame.document;
    std::string_view const text(reinterpret_cast<char const*>(answer.bytes.data()), answer.bytes.size());
    // (A frame of the page's own origin is in the page's encoding if it does not say.)
    html::EncodingHints hints = html::encoding_hints_of(answer.url);
    if (answer.origin.serialize() == origin_url.serialize() && answer.opaque_origin == opaque_origin_id && document->encoding != "UTF-8")
        hints.parent = text_encoding_from_label(document->encoding);
    new_document.mode_is_fixed = answer.made_for_media || (answer.srcdoc && answer.url.scheme == "about" && answer.url.serialize_path() == "srcdoc");
    if (answer.srcdoc)
        html::parse_document_into(new_document, decode_utf8(text), &frame_realm);
    else
        xml::parse_document_of_type(new_document, text, type, &frame_realm, hints);
    frame_realm.document_parsed();
    if (this->realm.frame_realm(*shown_in) == &frame_realm) {
        frame_realm.internals().tell_document_start();
        tell_frame(frame_realm, *shown_in, FramePoint::End);
    }
}

std::string* Realm::Internals::navigable_target_name()
{
    if (ended || discarded)
        return nullptr;
    if (world_of != nullptr)
        return world_of->navigable_target_name();
    if (holder == nullptr)
        return &top_level_target_name;
    auto const found = holder->navigables.find(frame_element);
    if (found == holder->navigables.end() || &found->second.window_proxy->record() != realm_record)
        return nullptr;
    return &found->second.target_name;
}

std::string const* Realm::Internals::child_target_name(ChildFrame const& child) const
{
    auto const found = navigables.find(child.container);
    return found == navigables.end() ? nullptr : &found->second.target_name;
}

Realm* Realm::frame_realm(dom::Element const& iframe)
{
    for (ChildFrame const& listed : m_internals->child_frames) {
        if (listed.container == &iframe)
            return listed.realm.get();
    }
    return nullptr;
}

void Realm::Internals::close_frame(dom::Element const& iframe, bool keep_window_proxy)
{
    frame_navigations.erase(&iframe);
    loads_let_go.erase(&iframe);
    lazy_frames.erase(const_cast<dom::Element*>(&iframe));
    // An iframe leaving the tree takes its frame's WindowProxy with it: put
    // back in, it has a new frame and a new one. An object or an embed takes
    // what it represented and the update it waited on, both of which it
    // decides again if it is put back.
    if (!keep_window_proxy) {
        end_frame_history(*this, iframe);
        navigables.erase(&iframe);
        embedder_states.erase(&iframe);
        embedder_updates.erase(&iframe);
    }
    auto const it = std::find_if(child_frames.begin(), child_frames.end(),
        [&iframe](ChildFrame const& listed) { return listed.container == &iframe; });
    if (it == child_frames.end())
        return;
    // Nothing of its runs again, its own frames' included; the realm itself
    // ends when the host's last entry into the agent has returned, and its
    // window and its frames' windows are closed from now on.
    trace("frame closed: " + (it->source.empty() ? std::string("about:blank") : it->source));
    // The page's host hears that the frame's document is gone, and those of
    // the frames inside it.
    {
        std::vector<ChildFrame const*> going { &*it };
        while (!going.empty()) {
            ChildFrame const* const one = going.back();
            going.pop_back();
            if (!one->realm)
                continue;
            tell_frame(*one->realm, *one->container, FramePoint::Gone);
            for (ChildFrame const& inside : one->realm->internals().child_frames)
                going.push_back(&inside);
        }
    }
    // The host keeps pointers into the documents of the page's frames (the
    // focused element, what it drew them from): it hears which ones go while
    // they are still here. A frame's realm has no hook of its own for it.
    Internals* top = this;
    while (top->parent_realm)
        top = top->parent_realm;
    if (top->hooks.documents_closing) {
        std::vector<dom::Document const*> documents;
        std::vector<Internals const*> pending { &it->realm->internals() };
        while (!pending.empty()) {
            Internals const* const at = pending.back();
            pending.pop_back();
            documents.push_back(at->document);
            for (std::unique_ptr<dom::Document> const& extra : at->extra_documents)
                documents.push_back(extra.get());
            for (ChildFrame const& listed : at->child_frames) {
                if (listed.realm)
                    pending.push_back(&listed.realm->internals());
            }
        }
        top->hooks.documents_closing(iframe, documents);
    }
    discard_windows(it->realm->internals());
    // (The windows inside it go with its document, which they still name: only
    // the frame's own has lost what it showed in.)
    if (!keep_window_proxy)
        it->realm->internals().unshown = true;
    erase_loop_work(it->realm->internals());
    it->away.end(); // (now, while its element is still there for the host to name)
    agent.closing.push_back(std::move(*it));
    child_frames.erase(it);
    load_settled();
}

Realm::Internals* Realm::Internals::realm_of(dom::Document const& target)
{
    // (A document is its own realm's, whichever world asks; one that a
    // world's script made is that world's.)
    std::vector<Internals*> pending = top_windows(*this);
    if (Internals* const page = agent.page; page != nullptr && page->desk)
        pending.push_back(&page->desk->internals());
    while (!pending.empty()) {
        Internals* const at = pending.back();
        pending.pop_back();
        if (at->document == &target)
            return at;
        for (std::unique_ptr<Realm> const& world : at->worlds) {
            for (std::unique_ptr<dom::Document> const& extra : world->internals().extra_documents) {
                if (extra.get() == &target)
                    return &world->internals();
            }
        }
        for (std::unique_ptr<dom::Document> const& extra : at->extra_documents) {
            if (extra.get() == &target)
                return at;
        }
        for (ChildFrame const& listed : at->child_frames)
            pending.push_back(&listed.realm->internals());
    }
    return nullptr;
}

namespace {

// Every element of a subtree, the root included, template contents too.
void walk_subtree(dom::Node& root, std::vector<dom::Node*>& out)
{
    std::vector<dom::Node*> pending { &root };
    while (!pending.empty()) {
        dom::Node* const current = pending.back();
        pending.pop_back();
        out.push_back(current);
        for (dom::Node* const child : current->children())
            pending.push_back(child);
        if (current->is_element()) {
            if (dom::ShadowRoot* const shadow = static_cast<dom::Element*>(current)->shadow_root())
                pending.push_back(shadow);
            if (dom::Node* const content = static_cast<dom::Element*>(current)->template_content())
                pending.push_back(content);
        }
    }
}

} // namespace

void Realm::Internals::adopt_into(dom::Document& target, dom::Node& node)
{
    if (&node.document() == &target)
        return;
    if (node.parent())
        frames_removed(node);
    // The realm the subtree's nodes were made in: its document's, or — the
    // document's frame having been taken out of its page, so that no list
    // names its realm any more — the one its root's wrapper names, while
    // that realm still stands.
    Internals* made_in = realm_of(node.document());
    if (made_in == nullptr && node.wrapper != nullptr) {
        if (js::RealmRecord const* const record = static_cast<NodeWrapper*>(node.wrapper)->home_realm(); record->host_defined != nullptr)
            made_in = &static_cast<Realm*>(record->host_defined)->internals();
    }
    target.adopt(node);
    Internals* const home = realm_of(target);
    if (!home)
        return;
    std::vector<dom::Node*> nodes;
    walk_subtree(node, nodes);
    // A node is an object of the realm it was made in, and adoption does not
    // change that (DOM, "create a node"): one no script has reached yet is
    // given its wrapper now, by that realm, so that the wrapper a script
    // meets later is not the adopting document's. From then on the natives
    // called on it work in the realm of the document it is in.
    js::Heap::NoCollect const guard(interpreter.heap());
    for (dom::Node* const moved : nodes) {
        if (!moved->wrapper && made_in != nullptr && &made_in->main_world() != &home->main_world())
            made_in->wrap(*moved);
        if (moved->wrapper)
            static_cast<NodeWrapper*>(moved->wrapper)->rehome(*home->realm_record);
    }
}

namespace {

// "Find a potential indicated element": the element whose id is `name`, else
// an a element whose name attribute is, in tree order.
dom::Element* potential_indicated_element(dom::Node& node, std::string_view name)
{
    dom::Element* named_anchor = nullptr;
    std::vector<dom::Node*> pending { &node };
    while (!pending.empty()) {
        dom::Node* const current = pending.back();
        pending.pop_back();
        if (current->is_element()) {
            auto& element = static_cast<dom::Element&>(*current);
            if (dom::Attr const* const id = element.find_attribute("id"); id && id->value == name)
                return &element;
            if (!named_anchor && element.is_html("a")) {
                if (dom::Attr const* const anchor = element.find_attribute("name"); anchor && anchor->value == name)
                    named_anchor = &element;
            }
        }
        auto const& children = current->children();
        for (auto it = children.rbegin(); it != children.rend(); ++it)
            pending.push_back(*it);
    }
    return named_anchor;
}

std::string fragment_percent_decoded(std::string_view text)
{
    auto const hex = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            int const high = hex(text[i + 1]);
            int const low = hex(text[i + 2]);
            if (high >= 0 && low >= 0) {
                out += static_cast<char>(high * 16 + low);
                i += 2;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

} // namespace

// HTML §7.4.6.4 "the indicated part of the document": the fragment as
// written names an element, else the fragment percent-decoded does; an empty
// fragment or "top" indicates the top of the document, which is no element.
void Realm::Internals::indicate_fragment()
{
    if (!document)
        return;
    dom::Element* target = nullptr;
    if (url.fragment && !url.fragment->empty()) {
        target = potential_indicated_element(*document, *url.fragment);
        if (!target) {
            std::string const decoded = sashfold::to_utf8(decode_utf8(fragment_percent_decoded(*url.fragment)));
            target = potential_indicated_element(*document, decoded);
        }
    }
    document->set_target(target);
    // Its indicated part is scrolled to: the element, or the top for an empty
    // fragment and for "top" (HTML §7.4.6.4).
    if (!url.fragment || !hooks.scroll_to)
        return;
    if (target)
        scroll_into_view(*this, *target, "start", "nearest", ScrollMoves::Behavior::Auto, false);
    else if (url.fragment->empty() || ascii_ci_equals(*url.fragment, "top"))
        hooks.scroll_to(*document, 0, 0);
}

void Realm::Internals::note_ancestor_origins(std::optional<std::string> const& container_policy)
{
    ancestor_origins.clear();
    if (parent_realm == nullptr || frame_element == nullptr)
        return;
    std::uint64_t const parent_opaque = document_origin(*parent_realm).opaque_id;
    AncestorOrigin const above { parent_realm->origin_url.serialize_origin(), parent_opaque };
    auto const same = [](AncestorOrigin const& a, AncestorOrigin const& b) { return a.text == b.text && a.opaque_id == b.opaque_id; };
    dom::Attr const* const now_set = frame_element->find_attribute("referrerpolicy");
    // (As it stood when the navigation here began.)
    std::string const policy = container_policy ? *container_policy : now_set ? now_set->value : std::string();
    bool masked = false;
    if (ascii_ci_equals(policy, "no-referrer"))
        masked = true;
    else if (ascii_ci_equals(policy, "same-origin"))
        masked = !same(above, { origin_url.serialize_origin(), document_origin(*this).opaque_id });
    ancestor_origins.push_back(masked ? AncestorOrigin { "null", new_opaque_identity() } : above);
    for (AncestorOrigin const& further : parent_realm->ancestor_origins) {
        // The documents of the hidden one's origin right above it are hidden too.
        masked = masked && same(further, above);
        ancestor_origins.push_back(masked ? AncestorOrigin { "null", new_opaque_identity() } : further);
    }
}

void Realm::Internals::frames_removed(dom::Node& subtree)
{
    // A popover or a dialog leaving its document is hidden, without events
    // (HTML §6.12 and §4.11.4, the removing steps).
    top_layer_removed(subtree);
    std::vector<dom::Node*> nodes;
    walk_subtree(subtree, nodes);
    for (dom::Node* const node : nodes) {
        if (node->is_element() && is_media_tag(*static_cast<dom::Element*>(node))) {
            if (Internals* const owner = realm_of(node->document()))
                media_removed(*owner, *static_cast<dom::Element*>(node));
            continue;
        }
        if (!node->is_element() || !is_navigable_container(*static_cast<dom::Element*>(node)))
            continue;
        if (Internals* const owner = realm_of(node->document())) {
            // Whichever world of the document took it out, and whichever put
            // it in: the frame is the document's.
            Internals& window = owner->main_world();
            window.close_frame(*static_cast<dom::Element*>(node));
        }
    }
}

void Realm::Internals::frames_inserted(dom::Node& subtree)
{
    std::vector<dom::Node*> nodes;
    walk_subtree(subtree, nodes);
    for (dom::Node* const node : nodes) {
        if (node->is_element() && static_cast<dom::Element*>(node)->is_html("meta")) {
            if (Internals* const owner = realm_of(node->document()))
                owner->meta_refresh(*static_cast<dom::Element*>(node));
            continue;
        }
        if (node->is_element() && is_media_tag(*static_cast<dom::Element*>(node))) {
            if (Internals* const owner = realm_of(node->document()))
                bindings::media_inserted(*owner, *static_cast<dom::Element*>(node));
            continue;
        }
        if (!node->is_element() || !is_navigable_container(*static_cast<dom::Element*>(node)))
            continue;
        dom::Element& iframe = *static_cast<dom::Element*>(node);
        // An object or an embed has no window at insertion: what it
        // represents is decided in a task after the script (§4.8.6, §4.8.7).
        if (ContainerKind const kind = container_kind(iframe); kind == ContainerKind::Object || kind == ContainerKind::Embed) {
            schedule_embedder_update(iframe);
            continue;
        }
        if (Internals* const owner = realm_of(node->document()); owner && !owner->open_blank_frame(iframe)) {
            FrameNavigation navigation;
            navigation.initial_insertion = true;
            owner->schedule_frame_navigation(iframe, std::move(navigation));
        }
    }
}

bool Realm::Internals::open_blank_frame(dom::Element& iframe)
{
    // Every iframe has its initial about:blank document before the next line
    // (HTML §4.8.5), and its load too when the iframe names nothing else: a
    // listener added after the insertion never sees that load. One whose src
    // or srcdoc names a document keeps it only until it navigates there, with
    // that document's load alone. An iframe in another document of this
    // realm's, one a script made, is in a document with no browsing context,
    // and gets no navigable at all.
    if (!iframe.is_connected() || &iframe.document() != document || realm.frame_realm(iframe) != nullptr)
        return true;
    bool const script = javascript_src(iframe, base_url()).has_value();
    bool const names_document = !script && !frame_source(iframe, base_url()).empty();
    if (script || names_document)
        frames_awaiting.insert(&iframe);
    arriving = {};
    arriving.initial_blank = true;
    // (An about:blank src names this very document, with a query and a
    // fragment of its own if it has them.)
    std::optional<net::Url> named;
    if (dom::Attr const* const src = iframe.find_attribute("src"); src && !names_document && !script && !container_srcdoc(iframe))
        named = net::parse_url(src->value, &base_url());
    bool const names_blank = named && named->scheme == "about" && named->serialize_path() == "blank";
    open_frame(iframe, 0, names_blank ? *named : *net::parse_url("about:blank"));
    frames_awaiting.erase(&iframe);
    // Keyed by its attributes, as a frame they opened is, not by the
    // about:blank it was opened on — unless it awaits what they name.
    for (ChildFrame& listed : child_frames) {
        if (listed.container == &iframe) {
            listed.initial_blank = true;
            listed.awaiting_navigation = names_document;
            listed.source = names_document ? std::string() : frame_source(iframe, base_url());
        }
    }
    if (script || names_document)
        return false;
    // (Its document stood at another place when it was last left.)
    if (auto const made = navigables.find(&iframe); made != navigables.end() && made->second.resume)
        return false;
    if (realm.frame_realm(iframe) != nullptr)
        fire_frame_load(iframe);
    return true;
}

void Realm::Internals::fire_frame_load(dom::Element& iframe)
{
    // (Not for a document whose own is still to come, or never will.)
    if (Realm const* const shown = realm.frame_realm(iframe);
        shown && (shown->m_internals->load_owed || shown->m_internals->load_stopped))
        return;
    realm.dispatch_event(&iframe, "load");
}

bool Realm::shadow_root_refused(dom::Element& host)
{
    return custom_element_disables_shadow(*m_internals, host);
}

void Realm::custom_element_inserted(dom::Element& element)
{
    Internals& in = *m_internals;
    // What is parsed into a template's contents is in no document a
    // class is defined for: it stays as written until it is put in one.
    if (in.custom_element_definitions.empty() || &element.document() != in.document || !element.is_connected())
        return;
    if (element.is_html("form") && in.form_associated.empty())
        return;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    // A form parsed after a form-associated element that names it by id.
    if (element.is_html("form")) {
        form_associated_check(in);
        perform_microtask_checkpoint();
        return;
    }
    custom_element_parsed(in, element);
    // The callbacks were called from no script: what they queued runs now.
    perform_microtask_checkpoint();
}

void Realm::media_inserted(dom::Element& element)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    bindings::media_inserted(in, element);
}

void Realm::frame_inserted(dom::Element& iframe)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    in.open_blank_frame(iframe);
}

namespace {

// An XML MIME type (MIME Sniffing §4.6): text/xml, application/xml, or a
// subtype ending in +xml, image/svg+xml among them.
bool is_xml_mime_type(std::string_view essence)
{
    return essence == "text/xml" || essence == "application/xml" || essence.ends_with("+xml");
}

// Whether an object or an embed shows a resource of this type as a document
// in a window of its own: markup, any XML (SVG too), text and JSON. HTML's
// object handler gives a window to every type that is not an image, and its
// embed steps only to a plugin's; Chrome and Firefox both give one to exactly
// the types they display as documents (embed-document.html, the embed and
// object variants of name-attribute.window.html, and frameElement.sub.html's
// SVG embed pass in both), and show fallback for an unknown type
// (object-in-object-fallback-2.html), so this follows the browsers.
bool shown_as_document(std::string_view essence)
{
    return essence.starts_with("text/") || essence == "application/json" || is_xml_mime_type(essence);
}

bool shown_as_image(std::string_view essence)
{
    return essence.starts_with("image/") && !is_xml_mime_type(essence);
}

// MIME Sniffing's rules for distinguishing if a resource is text or binary
// (§7.1): a byte order mark says text; a binary data byte in the first 1445
// says binary.
bool looks_binary(std::vector<std::uint8_t> const& bytes)
{
    std::size_t const length = std::min<std::size_t>(bytes.size(), 1445);
    if (length >= 2 && ((bytes[0] == 0xFE && bytes[1] == 0xFF) || (bytes[0] == 0xFF && bytes[1] == 0xFE)))
        return false;
    if (length >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF)
        return false;
    for (std::size_t i = 0; i < length; ++i) {
        std::uint8_t const byte = bytes[i];
        if (byte <= 0x08 || byte == 0x0B || (byte >= 0x0E && byte <= 0x1A) || (byte >= 0x1C && byte <= 0x1F))
            return true;
    }
    return false;
}

std::string essence_of(std::string_view type)
{
    return type.empty() ? std::string() : mime_essence(type);
}

// The object element's "determine the resource type" (§4.8.7): the response's
// Content-Type unless it is application/octet-stream or text/plain that sniffs
// as binary, where an image type attribute stands in; without a Content-Type,
// the type attribute. Empty for a type still unknown.
std::string object_resource_type(dom::Element const& object, FrameDocument const& answer)
{
    std::string const attribute = essence_of(attribute_or_empty(object, "type"));
    if (!answer.content_type.empty()) {
        std::string const given = essence_of(answer.content_type);
        bool const binary = given == "application/octet-stream" || (given == "text/plain" && looks_binary(answer.bytes));
        if (!binary)
            return given;
        return shown_as_image(attribute) ? attribute : std::string();
    }
    return attribute == "application/octet-stream" ? std::string() : attribute;
}

// An embed's type: its type attribute when that names a type shown as a
// document or an image, which HTML's "determine the type of the content" puts
// first; else the response's Content-Type.
std::string embed_resource_type(dom::Element const& embed, FrameDocument const& answer)
{
    std::string const attribute = essence_of(attribute_or_empty(embed, "type"));
    if (shown_as_document(attribute) || shown_as_image(attribute))
        return attribute;
    return essence_of(answer.content_type);
}

} // namespace

void Realm::Internals::schedule_embedder_update(dom::Element& element)
{
    if (!element.is_connected())
        return;
    Internals* const owner = realm_of(element.document());
    if (!owner)
        return;
    // As a frame's navigation: the element lives as long as its document, the
    // task as long as the document's realm, and only the update asked for
    // last goes ahead.
    std::uint64_t const number = owner->agent.next_sequence++;
    owner->embedder_updates[&element] = number;
    owner->post_task([owner, &element, number] { owner->run_embedder_update(element, number); });
}

void Realm::Internals::run_embedder_update(dom::Element& element, std::uint64_t number)
{
    auto const pending = embedder_updates.find(&element);
    if (pending == embedder_updates.end() || pending->second != number)
        return;
    embedder_updates.erase(pending);
    update_embedder(element);
}

bool Realm::Internals::embedder_blocked(dom::Element const& element) const
{
    // An ancestor media element, or an ancestor object that is not showing its
    // fallback content: one still to decide counts as showing something.
    for (dom::Node const* up = element.parent(); up != nullptr; up = up->parent()) {
        if (!up->is_element())
            continue;
        auto const& ancestor = static_cast<dom::Element const&>(*up);
        if (ancestor.is_html("video") || ancestor.is_html("audio"))
            return true;
        if (ancestor.is_html("object")) {
            auto const state = embedder_states.find(&ancestor);
            if (state == embedder_states.end() || state->second != Represents::Fallback)
                return true;
        }
    }
    // Not being rendered: display: none on the element or an ancestor, which
    // with no shadow trees are its flat-tree ancestors. A box of no size is
    // rendered, and so is content-visibility: hidden. With no host to compute
    // styles every element counts as rendered.
    if (hooks.computed_style) {
        for (dom::Node const* at = &element; at != nullptr; at = at->parent()) {
            if (!at->is_element())
                continue;
            css::ComputedStyle const* const style = hooks.computed_style(static_cast<dom::Element const&>(*at));
            if (style && style->display == css::Display::None)
                return true;
        }
    }
    return false;
}

void Realm::Internals::update_embedder(dom::Element& element)
{
    // An element of a document with a browsing context, fully active and in
    // the tree; any other one is left as it is.
    if (ended || discarded || &element.document() != document || !element.is_connected())
        return;
    bool const object = container_kind(element) == ContainerKind::Object;
    auto const recorded = embedder_states.find(&element);
    bool const was_fallback = recorded != embedder_states.end() && recorded->second == Represents::Fallback;
    std::optional<Represents> const before = recorded != embedder_states.end() ? std::optional(recorded->second) : std::nullopt;
    // What an object shows when it shows nothing of its own is its fallback
    // content; an embed represents nothing.
    Represents const nothing = object ? Represents::Fallback : Represents::Nothing;
    // What the element comes to represent: anything but a window closes the one
    // it had. A change is counted as a mutation, since the element is laid out
    // by it: an object's fallback is an ordinary box around its children. The
    // objects and embeds inside an object decide again when it starts or stops
    // showing its fallback. Then the event, at an element the document it
    // loaded has not taken out of the tree.
    auto const settle = [this, &element, object, was_fallback, before](Represents represents, std::string_view event) {
        if (represents != Represents::Navigable)
            close_frame(element);
        if (&element.document() != document || !element.is_connected())
            return;
        embedder_states[&element] = represents;
        if (before != represents)
            ++mutations;
        if (object && was_fallback != (represents == Represents::Fallback)) {
            std::vector<dom::Node*> nodes;
            walk_subtree(element, nodes);
            for (dom::Node* const node : nodes) {
                if (node == &element || !node->is_element())
                    continue;
                ContainerKind const kind = container_kind(*static_cast<dom::Element*>(node));
                if (kind == ContainerKind::Object || kind == ContainerKind::Embed)
                    schedule_embedder_update(*static_cast<dom::Element*>(node));
            }
        }
        if (!event.empty())
            realm.dispatch_event(&element, event);
    };
    if (embedder_blocked(element)) {
        settle(nothing, {});
        return;
    }
    // No data, or an empty one, is the object's fallback; no src, or an empty
    // one, the embed's nothing. Neither fires an event.
    dom::Attr const* const given = element.find_attribute(object ? "data" : "src");
    if (!given || given->value.empty()) {
        settle(nothing, {});
        return;
    }
    // A URL that does not parse is an object's error and an embed's nothing. A
    // javascript: URL is fetched as a network error, which Chrome and Firefox
    // both treat alike: no load at an embed, an error at an object
    // (embed-javascript-url.html, object-allowed-schemas.sub.window.html).
    std::optional<net::Url> const target = net::parse_url(given->value, &base_url());
    if (!target || target->scheme == "javascript") {
        settle(nothing, object ? "error" : "");
        return;
    }
    Realm* const shown = realm.frame_realm(element);
    std::uint64_t const mutations_from = shown ? shown->tree_mutation_count() + 1 : 0;
    // about:blank is never fetched: the window's document is an about:blank one.
    if (target->serialize(true) == "about:blank") {
        open_frame(element, mutations_from, target);
        settle(realm.frame_realm(element) ? Represents::Navigable : nothing, "load");
        return;
    }
    std::optional<FrameDocument> answer;
    // A window ten frames below the page opens none of its own, whatever the
    // URL, as for an iframe; the load fails.
    std::optional<std::vector<FrameAncestor>> const ancestors = frame_ancestors(*this);
    if (!ancestors) {
    } else if (target->scheme == "blob") {
        // A blob: URL is resolved in the blob URL store rather than fetched
        // (File API §8.4): the Blob's bytes and type, of the origin that made
        // the URL, under this document's object-src and policy. A URL not in
        // the store, never made or revoked, is a network error. A document the
        // host fetches is refused once two of the documents the frame would be
        // inside have its URL, since a page that frames itself once is fine; a
        // Blob's document that shows its own URL is refused alike.
        std::string const address = target->serialize(true);
        auto const entry = blob_for(*this, address);
        net::RequestGuard const guard = hooks.policy ? hooks.policy->guard(net::ResourceKind::Object) : net::RequestGuard {};
        auto const named = std::count_if(ancestors->begin(), ancestors->end(),
            [&](FrameAncestor const& ancestor) { return ancestor.address == address; });
        if (entry && named < 2 && !(guard.refusal && guard.refusal(*target, false))) {
            answer = FrameDocument {};
            answer->bytes = entry->bytes;
            answer->content_type = entry->type;
            answer->url = *target;
            answer->origin = entry->origin;
            answer->opaque_origin = entry->opaque_origin;
            if (hooks.policy)
                answer->policy = *hooks.policy;
        }
    } else if (hooks.frame_document) {
        answer = hooks.frame_document(element, fallback_base_url(), hooks.policy, *ancestors, target);
    }
    // A load that failed — a network error, a refusal, or an HTTP status that
    // is not a success — is an object's error and fallback (§4.8.7 names a 404),
    // and an embed's load with nothing to show, as Chrome fires it
    // (embed-network-error.sub.html).
    if (!answer || answer->status < 200 || answer->status > 299) {
        std::string_view failure_event = "load";
        if (object)
            failure_event = "error";
        settle(nothing, failure_event);
        return;
    }
    std::string const type = object ? object_resource_type(element, *answer) : embed_resource_type(element, *answer);
    if (shown_as_document(type)) {
        // A window, named as the element is now when it is made, navigated to
        // the response; the document's load is the element's.
        open_frame_document(element, std::move(*answer), "url:" + target->serialize(), mutations_from, false);
        settle(realm.frame_realm(element) ? Represents::Navigable : nothing, "load");
        return;
    }
    if (shown_as_image(type)) {
        // A picture an object cannot render, one that does not decode, is its
        // fallback, with no event: the load event is for a resource shown
        // (HTML §4.8.7, "if the image cannot be rendered … jump to the step
        // below labeled fallback").
        if (object && hooks.image_decodes && !hooks.image_decodes(answer->bytes)) {
            settle(nothing, {});
            return;
        }
        settle(Represents::Image, "load");
        return;
    }
    // A type shown neither way: an object's fallback with no event, as both
    // browsers show it for an unknown type; an embed's nothing, with the load
    // it gets for a failed load. HTML's "display no plugin" fires none there.
    settle(nothing, object ? "" : "load");
}

bool Realm::Internals::wait_lazily(dom::Element& iframe, FrameNavigation& navigation)
{
    if (navigation.target || navigation.reload || !loads_lazily(iframe) || !hooks.layout_box || scripts_sandboxed())
        return false;
    frame_navigations.erase(&iframe);
    lazy_frames[&iframe] = std::move(navigation);
    lazy_measured_at = -1;
    return true;
}

void Realm::Internals::resume_lazy_frame(dom::Element& iframe)
{
    auto const waiting = lazy_frames.find(&iframe);
    if (waiting == lazy_frames.end())
        return;
    FrameNavigation navigation = std::move(waiting->second);
    lazy_frames.erase(waiting);
    navigation.near_view = true;
    schedule_frame_navigation(iframe, std::move(navigation));
}

bool Realm::Internals::near_view(dom::Element const& iframe)
{
    std::optional<LayoutBox> const box = iframe.is_connected() && hooks.layout_box ? hooks.layout_box(iframe) : std::nullopt;
    if (!box)
        return false;
    // Near is within one more view of what is seen, on every side.
    std::pair<int, int> const scroll = hooks.scroll_position ? hooks.scroll_position(*document) : std::pair<int, int> { 0, 0 };
    float const width = hooks.viewport_width;
    float const height = hooks.viewport_height;
    float const x = box->x - static_cast<float>(scroll.first);
    float const y = box->y - static_cast<float>(scroll.second);
    return x + box->width >= -width && x <= 2 * width && y + box->height >= -height && y <= 2 * height;
}

bool Realm::Internals::update_lazy_frames()
{
    if (lazy_frames.empty() || !hooks.layout_box || !document)
        return false;
    // (Measured again as the intersection observers' targets are.)
    double const time = now();
    std::pair<int, int> const scroll = hooks.scroll_position ? hooks.scroll_position(*document) : std::pair<int, int> { 0, 0 };
    std::uint64_t const changes = realm.tree_mutation_count();
    bool const moved = changes != lazy_mutations || scroll != lazy_scroll;
    if (lazy_measured_at >= 0 && time - lazy_measured_at < (moved ? 50 : 250))
        return false;
    lazy_measured_at = time;
    lazy_mutations = changes;
    lazy_scroll = scroll;
    std::vector<dom::Element*> near;
    for (auto const& [iframe, navigation] : lazy_frames) {
        if (near_view(*iframe))
            near.push_back(iframe);
    }
    for (dom::Element* const iframe : near)
        resume_lazy_frame(*iframe);
    return !near.empty();
}

void Realm::Internals::schedule_frame_navigation(dom::Element& iframe, FrameNavigation navigation)
{
    if (!iframe.is_connected())
        return;
    Internals* const owner = realm_of(iframe.document());
    if (!owner)
        return;
    // A document that is still loading gives its place to what its container
    // is made to name: as it stood when that was asked.
    if (Realm* const there = owner->realm.frame_realm(iframe); there && !navigation.target && !there->internals().load_over)
        navigation.in_place = true;
    if (!navigation.near_view && owner->wait_lazily(iframe, navigation))
        return;
    // One that waits lazily has nothing yet to load again.
    if (navigation.reload && loads_lazily(iframe)
        && std::ranges::any_of(owner->child_frames, [&](ChildFrame const& child) { return child.container == &iframe && child.awaiting_navigation; }))
        return;
    owner->lazy_frames.erase(&iframe);
    // The iframe lives as long as its document, and the task as long as the
    // document's realm: it goes when that realm ends. Only the navigation
    // asked for last goes ahead, as a new navigation ends an ongoing one.
    dom::Attr const* const policy = iframe.find_attribute("referrerpolicy");
    navigation.container_policy = policy ? policy->value : std::string();
    // The document there is asked at once whether it may be left, unless a
    // script runs in it or it only goes to another part of itself.
    if (Realm* const there = owner->realm.frame_realm(iframe); there && !navigation.initial_insertion && !there->internals().unloading) {
        if (there->internals().asked_to_leave)
            return;
        std::optional<net::Url> goes_to = navigation.target;
        if (!goes_to && !container_srcdoc(iframe)) {
            if (dom::Attr const* const src = iframe.find_attribute("src"); src && !src->value.empty())
                goes_to = net::parse_url(src->value, &owner->base_url());
        }
        bool const stays = goes_to
            && (goes_to->scheme == "javascript"
                || (!navigation.target && goes_to->fragment && goes_to->serialize(true) == there->internals().url.serialize(true)));
        if (!stays) {
            if (!there->may_leave(navigation.reload) || owner->ended || owner->discarded || !iframe.is_connected() || owner->realm.frame_realm(iframe) != there)
                return;
            navigation.agreed = true;
        }
    }
    owner->loads_let_go.erase(&iframe);
    if (navigation.target && navigation.target->scheme != "javascript") {
        for (ChildFrame& child : owner->child_frames) {
            if (child.container == &iframe && std::exchange(child.awaiting_navigation, false))
                owner->loads_let_go.insert(&iframe);
        }
    }
    std::uint64_t const number = owner->agent.next_sequence++;
    owner->frame_navigations[&iframe] = number;
    owner->post_task([owner, &iframe, number, navigation = std::move(navigation)] {
        owner->navigate_frame(iframe, number, navigation);
        owner->load_settled();
        if (Realm* const shown = owner->realm.frame_realm(iframe))
            shown->internals().load_settled();
    });
}

void Realm::Internals::navigate_frame(dom::Element& iframe, std::uint64_t number, FrameNavigation const& navigation)
{
    // Only an iframe still in this document, and only the navigation of it
    // asked for last: a later one, or the parse's opening of the frame, has
    // taken this one's place.
    if (&iframe.document() != document || !iframe.is_connected())
        return;
    auto const pending = frame_navigations.find(&iframe);
    if (pending == frame_navigations.end() || pending->second != number)
        return;
    frame_navigations.erase(pending);
    // An object or an embed has no src or srcdoc to navigate by: a navigation
    // to no URL of its own decides again what its attributes name.
    if (ContainerKind const kind = container_kind(iframe); !navigation.target && (kind == ContainerKind::Object || kind == ContainerKind::Embed)) {
        update_embedder(iframe);
        return;
    }
    // A javascript: URL, navigated to or named by a src, runs in the frame's
    // document; a src's is run at the ask of the iframe's document, under its
    // policy.
    if (navigation.target && navigation.target->scheme == "javascript") {
        run_javascript_url(iframe, *navigation.target, navigation);
        return;
    }
    if (!navigation.target) {
        if (std::optional<net::Url> const script = javascript_src(iframe, base_url())) {
            if (source_refused(iframe, *script))
                return;
            FrameNavigation from_attributes = navigation;
            from_attributes.initiator_origin = origin_url;
            from_attributes.initiator_opaque_origin = document_origin(*this).opaque_id;
            run_javascript_url(iframe, *script, from_attributes);
            return;
        }
    }
    if (navigation.initial_insertion && resume_frame(iframe))
        return;
    // Anything else opens a new document in the frame.
    std::string const key = navigation.target ? navigation.target->serialize() : frame_source(iframe, base_url());
    Realm* const there = realm.frame_realm(iframe);
    std::uint64_t mutations_from = 0;
    FrameArrival arrival;
    if (there != nullptr) {
        Internals& window = there->internals();
        std::optional<net::Url> goes_to = navigation.target;
        if (!goes_to && !container_srcdoc(iframe)) {
            if (dom::Attr const* const src = iframe.find_attribute("src"); src && !src->value.empty())
                goes_to = net::parse_url(src->value, &base_url());
        }
        // The attributes name another part of the document that is there.
        if (!navigation.target && !navigation.initial_insertion && goes_to && goes_to->fragment
            && goes_to->serialize(true) == window.url.serialize(true)) {
            window.navigate_to_fragment(*goes_to, !window.load_over);
            // (One of another origin loads as any navigation would: whether
            // it stayed at its document is not this page's to learn.)
            if (realm.frame_realm(iframe) == there && window.origin_url.serialize_origin() != origin_url.serialize_origin())
                fire_frame_load(iframe);
            return;
        }
        // It takes the place of the one there in the history when that is
        // the blank one it began with, one still loading that the attributes
        // take it from, or one at the very address (HTML §7.4.2.2).
        bool const initial = window.history_place == nullptr || window.history_place->initial_blank;
        net::Url const& asker = navigation.target ? navigation.initiator_origin : origin_url;
        bool const same_address = goes_to && !navigation.post && goes_to->serialize() == window.url.serialize()
            && asker.serialize_origin() == window.origin_url.serialize_origin();
        arrival.replace = navigation.initial_insertion || navigation.in_place || initial || same_address || (!navigation.target && !window.load_over);
        if (navigation.reload && !initial)
            arrival.place = window.history_place;
        // (Its beforeunload listeners may say otherwise, or go elsewhere.)
        if ((!navigation.agreed && !there->may_leave(navigation.reload)) || realm.frame_realm(iframe) != there || !iframe.is_connected() || frame_navigations.contains(&iframe))
            return;
        mutations_from = there->tree_mutation_count() + 1;
    }
    arrival.post = navigation.post;
    arrival.container_policy = navigation.container_policy;
    if (navigation.referrer) {
        arrival.referrer = *navigation.referrer;
    } else {
        std::optional<net::Url> const named = navigation.target ? navigation.target : net::parse_url(key.starts_with("src:") ? key.substr(4) : "about:srcdoc");
        dom::Attr const* const policy = iframe.find_attribute("referrerpolicy");
        arrival.referrer = named ? referrer_for(*this, *named, policy ? std::string_view(policy->value) : std::string_view()) : std::string();
    }
    if (is_desk) {
        // (An about:blank document is of the origin that sent it there.)
        origin_url = navigation.initiator_origin;
        opaque_origin_id = navigation.initiator_opaque_origin;
        domain.share(OriginDomain());
    }
    // Nothing takes a window of its own to a data: URL, and one opened for it
    // is not kept.
    if (is_desk && navigation.target && navigation.target->scheme == "data") {
        console("error", "Not allowed to navigate a window to a data: URL.");
        if (there != nullptr && there->internals().auxiliary && there->internals().history_place && there->internals().history_place->initial_blank)
            close_auxiliary_window(there->internals(), there->internals());
        return;
    }
    trace("frame navigates: " + (key.empty() ? std::string("about:blank") : key));
    arriving = std::move(arrival);
    if (open_frame(iframe, mutations_from, navigation.target, navigation.post.get()) && iframe.is_connected())
        fire_frame_load(iframe);
}

std::optional<std::string> Realm::Internals::evaluate_javascript_url(net::Url const& script_url)
{
    // HTML's "evaluate a javascript: URL": what follows the scheme,
    // percent-decoded, run as a classic script in the frame's document — not
    // at all where its sandbox keeps scripts off — whose string completion is
    // the markup of the document that replaces it.
    std::string const text = script_url.serialize();
    auto const hex = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string source;
    for (std::size_t i = std::string_view("javascript:").size(); i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
            source += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            source += text[i];
        }
    }
    std::optional<std::string> result;
    if (!scripts_sandboxed()) {
        Entry const entry(*this);
        ++stats.scripts_run;
        js::Outcome const outcome = interpreter.run_script(std::string_view(source), "javascript: URL");
        if (!outcome.ok) {
            ++stats.scripts_failed;
            if (interpreter.terminated())
                console("error", "script stopped: javascript: URL");
            else
                report_uncaught(outcome.value, "javascript: URL");
        } else if (outcome.value.is_string()) {
            // Read before the entry's checkpoint can collect it.
            std::u32string text32 = decode_utf8(outcome.value.as_string()->to_utf8(), true);
            for (char32_t& c : text32) {
                if (c >= 0xD800 && c <= 0xDFFF)
                    c = 0xFFFD; // (half a pair stands for nothing in a document)
            }
            result = sashfold::to_utf8(text32);
        }
    }
    return result;
}

void Realm::Internals::run_javascript_url(dom::Element& iframe, net::Url const& script_url, FrameNavigation const& navigation)
{
    auto const existing = std::find_if(child_frames.begin(), child_frames.end(),
        [&iframe](ChildFrame const& listed) { return listed.container == &iframe; });
    if (existing == child_frames.end())
        return; // no document for it to run in
    Realm& frame = *existing->realm;
    Internals& target = frame.internals();
    bool const initial_blank = existing->initial_blank;
    // Only a document of the origin of the frame's document runs script in it.
    if (!navigation.initiator_is_frame
        && (navigation.initiator_origin.serialize_origin() != target.origin_url.serialize_origin()
            || navigation.initiator_opaque_origin != document_origin(target).opaque_id))
        return;
    std::optional<std::string> const result = target.evaluate_javascript_url(script_url);
    // The script may have closed or replaced the frame itself.
    if (realm.frame_realm(iframe) != &frame || !iframe.is_connected())
        return;
    // A form on its way into the frame, which the script may have sent there,
    // is what the frame goes to.
    if (std::any_of(agent.planned_submissions.begin(), agent.planned_submissions.end(),
            [&target](auto const& planned) { return planned.first.second == &target; }))
        return;
    if (!result) {
        // The document stays; the insertion's own load event is still owed.
        if (navigation.initial_insertion && initial_blank)
            fire_frame_load(iframe);
        return;
    }
    // A new document from the string, at the old one's URL, of the origin of
    // the document that asked, under the old one's policy.
    FrameDocument answer;
    answer.bytes.assign(result->begin(), result->end());
    answer.content_type = "text/html";
    answer.url = target.url;
    answer.origin = navigation.initiator_origin;
    answer.opaque_origin = navigation.initiator_opaque_origin;
    answer.srcdoc = true;
    if (target.hooks.policy)
        answer.policy = *target.hooks.policy;
    std::uint64_t const mutations_from = frame.tree_mutation_count() + 1;
    trace("frame navigates: " + script_url.serialize());
    open_frame_document(iframe, std::move(answer), navigation.target ? "url:" + script_url.serialize() : frame_source(iframe, base_url()), mutations_from, false);
    if (iframe.is_connected())
        fire_frame_load(iframe);
}

// HTML's "allowed by sandboxing to navigate": script in `source`'s document
// may navigate its own document and its descendants' whatever its sandbox;
// another frame only without the sandboxed navigation flag, and only one that
// is of its origin or inside a document of it, as every engine has it; the top only
// without the sandboxed top-level navigation flag (no user activation is
// tracked, so the flag without it is the one asked).
bool allowed_by_sandboxing(Realm::Internals const& asking, Realm::Internals const& target)
{
    Realm::Internals const& source = asking.main_world();
    if (&source == &target)
        return true;
    if (target.parent_realm == nullptr) {
        Realm::Internals const* top = &source;
        while (top->parent_realm != nullptr)
            top = top->parent_realm;
        if (top == &target)
            return (source.sandbox_flags & sandboxing::top_navigation) == 0;
        // Another top-level window: one it opened itself, or no sandbox.
        return (source.sandbox_flags & sandboxing::navigation) == 0
            || (target.auxiliary && target.auxiliary->only_navigator == source.window_proxy());
    }
    for (Realm::Internals const* up = target.parent_realm; up != nullptr; up = up->parent_realm) {
        if (up == &source)
            return true;
    }
    if (source.sandbox_flags & sandboxing::navigation)
        return false;
    for (Realm::Internals const* at = &target; at != nullptr; at = at->parent_realm) {
        if (same_origin_domain(snapshot_of(source), snapshot_of(*at)))
            return true;
    }
    return false;
}

void Realm::Internals::navigate_to_fragment(net::Url const& target_url, bool in_place)
{
    trace("navigate to a fragment: " + target_url.serialize());
    // (No fragment and an empty one are the same place to a page.)
    bool const changed = target_url.fragment.value_or("") != url.fragment.value_or("");
    in_place = in_place || !changed;
    std::string old_url = url.serialize();
    // (A page's host hears of its own below, with the scrolling to do.)
    bool const hosts = parent_realm == nullptr && hooks.navigated_to_fragment;
    change_history(*this, target_url, nullptr, !in_place, !hosts);
    history_state = js::Value {};
    if (hosts)
        hooks.navigated_to_fragment(target_url, in_place);
    if (changed)
        fire_popstate(*this);
    if (!hosts && (parent_realm != nullptr || hooks.scrolls_itself))
        indicate_fragment();
    if (changed)
        queue_hashchange(*this, std::move(old_url), target_url.serialize());
}

bool Realm::Internals::navigate_from_location(net::Url const& target_url, Internals& source, NavigationManner how,
    std::shared_ptr<net::PostedForm const> const& post)
{
    bool const reload = how.reload;
    // A document is navigated as one, whichever of its worlds' windows it is
    // asked of.
    if (world_of != nullptr)
        return world_of->navigate_from_location(target_url, source, how, post);
    // A reload asks no sandbox: Location's reload() reloads the navigable of
    // the Location's own document, which is not a navigation by `source`.
    if (!reload && !allowed_by_sandboxing(source, *this))
        return false;
    // The fragment alone, on this document (HTML's "navigate to a fragment"):
    // the URL at once, and hashchange at the window after the script when the
    // fragment is not the one the URL had (HTML's "update document for history
    // step application"). Nothing is loaded: a page's host only records it.
    if (!reload && !post && target_url.fragment && target_url.serialize(true) == url.serialize(true)) {
        if (how.script && history_too_busy())
            return true;
        navigate_to_fragment(target_url,
            how.in_place || (how.script && !load_over && !has_transient_activation(source)));
        return true;
    }
    // A form's submission that still waits gives way to what is asked now (not
    // to a script run in the document, which may leave it there).
    if (!how.form && target_url.scheme != "javascript")
        std::erase_if(agent.planned_submissions, [this](auto const& planned) { return planned.first.second == this; });
    // A document being left goes where it is being taken (HTML §7.4.2.2: the
    // unload counter is above zero).
    if (page_unloading() || asked_to_leave)
        return true;
    // A javascript: URL is run here, in a task of its own, and leaves the page
    // where it is unless it has a string to show in its place. Only a document
    // of the page's own origin runs script in it.
    if (holder == nullptr && target_url.scheme == "javascript") {
        if (source.origin_url.serialize_origin() != origin_url.serialize_origin()
            || document_origin(source).opaque_id != document_origin(*this).opaque_id
            || source.javascript_url_refused(target_url))
            return true;
        post_task([this, target_url] {
            if (std::optional<std::string> const made = evaluate_javascript_url(target_url); made && !page_unloading())
                replace_document_text(*this, *made);
        });
        return true;
    }
    // A page with a host is navigated by its host.
    if (holder == nullptr && hooks.navigate) {
        trace("navigate: " + target_url.serialize());
        how.in_place = how.in_place || (!post && target_url.serialize() == url.serialize());
        if (!how.referrer_given)
            how.referrer = how.no_referrer ? std::string() : reload ? referrer : referrer_for(source, target_url, how.referrer_policy);
        hooks.navigate(target_url, post, how);
        return true;
    }
    // A page with no host to navigate it keeps the URL alone.
    if (holder == nullptr || frame_element == nullptr) {
        take_address(target_url);
        return true;
    }
    // A frame's navigation is its iframe's, in a task after the script; the
    // document of a frame that has closed navigates nothing.
    if (holder->realm.frame_realm(*frame_element) != &realm)
        return true;
    if (target_url.scheme == "javascript" && source.javascript_url_refused(target_url))
        return true;
    FrameNavigation navigation;
    // A reload of an srcdoc document reads the srcdoc again.
    if (!reload || url.serialize(true) != "about:srcdoc")
        navigation.target = target_url;
    navigation.reload = reload;
    navigation.post = post;
    // A document still loading is replaced by what its scripts or its forms
    // go to, unless the reader asked.
    navigation.in_place = how.in_place || (how.script && !load_over && !has_transient_activation(source))
        || (how.form && &source.main_world() == this && !load_over);
    navigation.referrer = how.no_referrer ? std::string() : reload ? referrer : referrer_for(source, target_url, how.referrer_policy);
    navigation.initiator_origin = source.origin_url;
    navigation.initiator_opaque_origin = document_origin(source).opaque_id;
    navigation.initiator_is_frame = &source.main_world() == this;
    trace("navigate: " + target_url.serialize());
    holder->schedule_frame_navigation(*frame_element, std::move(navigation));
    return true;
}

// --- Events from the host ----------------------------------------------------------------

bool Realm::navigate(net::Url const& target)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    return in.navigate_from_location(target, in);
}

bool Realm::completely_loaded() const
{
    return m_internals->main_world().load_over;
}

std::optional<std::string> Realm::target_name() const
{
    std::string const* const name = m_internals->navigable_target_name();
    if (!name)
        return std::nullopt;
    return *name;
}

void Realm::focus_moved(dom::Element const* previous, dom::Element const* now)
{
    if (previous == now)
        return;
    fire_focus_events(*m_internals, previous, now);
}

void Realm::blurred(dom::Element const& element, dom::Element const* next)
{
    fire_blur_events(*m_internals, element, next);
}

void Realm::focused(dom::Element const& element, dom::Element const* previous)
{
    fire_focus_in_events(*m_internals, element, previous);
}

void Realm::sequential_focus(bool backward)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    bindings::sequential_focus(in, backward);
}

dom::Element const* Realm::focused_in_tree()
{
    return bindings::focused_element(*m_internals);
}

bool Realm::Internals::page_visible() const
{
    if (unloading)
        return false;
    Internals const* top = this;
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    return !top->hooks.document_visible || top->hooks.document_visible();
}

void Realm::Internals::fire_at_window(std::string_view interface, std::string_view type, bool bubbles, bool cancelable)
{
    HostEntry const host(agent);
    js::Interpreter::RealmScope const inside(interpreter, realm_record);
    js::Interpreter::Roots const roots(interpreter);
    EventObject* const event = new_event(interface, type, bubbles, cancelable);
    interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->target_is_document = true;
    dispatch(*event, window_proxy());
}

bool Realm::Internals::page_unloading() const
{
    for (Internals const* at = this; at != nullptr; at = at->parent_realm) {
        if (at->unloading)
            return true;
    }
    return false;
}

bool Realm::Internals::asks_before_leaving() const
{
    auto const handler = window_handlers.find("beforeunload");
    return has_been_active && !(sandbox_flags & sandboxing::modals)
        && ((handler != window_handlers.end() && (handler->second.from_attribute || handler->second.function.is_object()))
            || std::ranges::any_of(window_listeners, [](ListenerEntry const& entry) { return entry.type == "beforeunload"; }));
}

bool Realm::guards_leaving() const
{
    Internals const& in = *m_internals;
    if (in.asks_before_leaving())
        return true;
    return std::ranges::any_of(in.child_frames, [](ChildFrame const& frame) { return frame.realm && frame.realm->guards_leaving(); });
}

bool Realm::go_to_step(int step) { return bindings::go_to_step(*m_internals, step); }

bool Realm::may_leave(bool reload)
{
    Internals& in = *m_internals;
    if (in.unloading)
        return true;
    // (Held to the end: a listener may take away the frame it is in.)
    Internals::HostEntry const host(in.agent);
    {
        js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
        js::Interpreter::Roots const roots(in.interpreter);
        EventObject* const event = in.new_event("BeforeUnloadEvent", "beforeunload", false, true);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        event->target_is_document = true;
        in.asked_to_leave = true;
        ++in.agent.leaving;
        in.dispatch(*event, in.window_proxy());
        --in.agent.leaving;
        in.asked_to_leave = false;
        bool const wrote = !event->members.empty() && event->members[0].is_string() && event->members[0].as_string()->length() != 0;
        if ((event->default_prevented || wrote) && in.asks_before_leaving() && !in.interpreter.terminated()
            && !in.ask_reader(reload ? HostHooks::DialogKind::Reload : HostHooks::DialogKind::Leave, {}, {}).accepted)
            return false;
    }
    // (By place in the list, asked again each time: a listener may take a
    // frame away.)
    for (std::size_t i = 0; i < in.child_frames.size(); ++i) {
        if (in.child_frames[i].realm && !in.child_frames[i].realm->may_leave(reload))
            return false;
    }
    return true;
}

void Realm::Internals::unload_document()
{
    // (Held to the end: a listener may take away the frame it is in.)
    HostEntry const host(agent);
    if (std::exchange(unloading, true))
        return;
    ++agent.leaving;
    hearing_unload = true;
    fire_at_window("PageTransitionEvent", "pagehide", true, true);
    if (std::exchange(told_visible, false).value_or(true))
        realm.dispatch_event(document, "visibilitychange", EventInit { .bubbles = true });
    fire_at_window("Event", "unload", false, false);
    hearing_unload = false;
    --agent.leaving;
    for (std::size_t i = 0; i < child_frames.size(); ++i) {
        if (child_frames[i].realm)
            child_frames[i].realm->internals().unload_document();
    }
}

void Realm::unload() { m_internals->unload_document(); }

bool Realm::Internals::may_show_dialogs() const
{
    if (page_unloading() || (sandbox_flags & sandboxing::modals))
        return false;
    Internals const* top = this;
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    return top == this || same_origin_domain(snapshot_of(main_world()), snapshot_of(*top));
}

HostHooks::DialogAnswer Realm::Internals::ask_reader(HostHooks::DialogKind kind, std::string const& message, std::string const& text)
{
    Internals const* top = this;
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    if (top->hooks.dialog)
        return top->hooks.dialog(kind, message, text);
    // Nobody to ask: said on the console, and dismissed.
    if (kind == HostHooks::DialogKind::Alert)
        console("info", "alert: " + message);
    else if (kind == HostHooks::DialogKind::Confirm)
        console("info", "confirm: " + message + " (answered no)");
    else if (kind == HostHooks::DialogKind::Prompt)
        console("info", "prompt: " + message + " (canceled)");
    return {};
}

bool Realm::frame_is_away(dom::Element const& container) const
{
    for (ChildFrame const& listed : m_internals->main_world().child_frames) {
        if (listed.container == &container)
            return listed.away.link != nullptr;
    }
    return false;
}

void Realm::away_frame_loaded(dom::Element& container)
{
    Internals* const holder = m_internals->realm_of(container.document());
    if (!holder)
        return;
    Internals& in = holder->main_world();
    bool const owed = in.frame_navigations.erase(&container) != 0;
    Realm* const stand_in = in.realm.frame_realm(container);
    if (!stand_in || !container.is_connected())
        return;
    // The first time the stand-in's own load was held for this one, and
    // brings the frame's with it; after that each load of the page there is
    // one of the frame's.
    if (owed && stand_in->internals().load_owed)
        stand_in->internals().load_settled();
    else
        in.fire_frame_load(container);
    in.load_settled();
}

bool Realm::look_at_visibility()
{
    Internals& in = *m_internals;
    bool const visible = in.page_visible();
    if (in.parent_realm == nullptr && in.agent.page == &in) {
        // (Seen again: the frame it has been waiting to make is due now.)
        if (visible && !in.agent.seen && std::isfinite(in.agent.last_rendering_update))
            in.agent.last_rendering_update = std::min(in.agent.last_rendering_update, in.now() - 1000.0 / 60.0);
        in.agent.seen = visible;
    }
    std::optional<bool> const told = std::exchange(in.told_visible, visible);
    bool changed = false;
    if (told && *told != visible) {
        dispatch_event(in.document, "visibilitychange", EventInit { .bubbles = true });
        changed = true;
    }
    if (visible)
        media_streams_seen(in);
    // (By place in the list, asked again each time: a listener may take a
    // frame away.)
    for (std::size_t i = 0; i < in.child_frames.size(); ++i) {
        if (in.child_frames[i].realm && in.child_frames[i].realm->look_at_visibility())
            changed = true;
    }
    return changed;
}

bool Realm::dispatch_event(dom::Node* target, std::string_view type, EventInit init)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    // pageshow and pagehide are PageTransitionEvents (persisted: false here).
    std::string_view const interface = type == "pageshow" || type == "pagehide" ? "PageTransitionEvent" : "Event";
    EventObject* event = in.new_event(interface, type, init.bubbles, init.cancelable);
    in.interpreter.root(js::Value::object(event));
    event->composed = init.composed;
    event->is_trusted = true;
    // The window's load and pageshow say the document is their target.
    event->target_is_document = target == nullptr && (type == "load" || type == "pageshow");
    js::Object* target_object = target ? in.wrap(*target) : in.window_proxy();
    return in.dispatch(*event, target_object);
}

namespace {

// What the pointer is over and what is pressed are styles' to show (:hover,
// :active): a change some rule reads counts as one of style, or the host
// would show it only with the next change a script makes.
template<typename Set>
void set_state(Realm::Internals& in, Set const& set)
{
    std::uint64_t const before = in.document->state_version();
    set(*in.document);
    if (in.document->state_version() == before || !in.document->pointer_states_read)
        return;
    ++in.mutations;
    ++in.style_mutations;
}

void point_at(Realm::Internals& in, dom::Element* element)
{
    set_state(in, [&](dom::Document& document) { document.set_hovered(element, control_of_label_at(element)); });
}

void press_on(Realm::Internals& in, dom::Element* element, bool with_label = true)
{
    set_state(in, [&](dom::Document& document) { document.set_active(element, with_label ? control_of_label_at(element) : nullptr); });
}

}

bool Realm::dispatch_mouse_event(dom::Node& target, std::string_view type, MouseInit const& init)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    // The enter and leave pairs neither bubble nor cancel (UI Events
    // §5.3.3); every other mouse event does both.
    bool const boundary_pair = type == "mouseenter" || type == "mouseleave" || type == "pointerenter" || type == "pointerleave";
    bool const of_capture = type == "gotpointercapture" || type == "lostpointercapture";
    EventObject* event = in.new_event(init.pointer ? "PointerEvent" : "MouseEvent", type, !boundary_pair, !boundary_pair && !of_capture);
    in.interpreter.root(js::Value::object(event));
    if (type == "click")
        in.click_point = init.trusted && init.detail > 0 ? std::optional(std::pair { init.client_x, init.client_y }) : std::nullopt;
    // Where an image button is clicked goes with the form it submits.
    if (type == "click" && target.is_element() && static_cast<dom::Element&>(target).is_html("input")) {
        auto const& button = static_cast<dom::Element const&>(target);
        std::pair<int, int> at { 0, 0 };
        std::optional<LayoutBox> const box = init.detail > 0 && in.hooks.layout_box ? in.hooks.layout_box(button) : std::nullopt;
        if (box && init.trusted) {
            std::pair<int, int> const scroll = in.hooks.scroll_position ? in.hooks.scroll_position(*in.document) : std::pair<int, int> { 0, 0 };
            at = { std::max(0, init.client_x + scroll.first - static_cast<int>(std::lround(box->x))),
                std::max(0, init.client_y + scroll.second - static_cast<int>(std::lround(box->y))) };
        }
        in.image_clicks[&button] = at;
    }
    event->is_trusted = init.trusted;
    event->composed = true;
    event->client_x = init.client_x;
    event->client_y = init.client_y;
    event->screen_x = init.client_x;
    event->screen_y = init.client_y;
    event->button = init.button;
    event->buttons = init.buttons;
    event->movement_x = init.movement_x;
    event->movement_y = init.movement_y;
    event->detail = init.detail;
    event->ctrl_key = init.ctrl;
    event->shift_key = init.shift;
    event->alt_key = init.alt;
    event->meta_key = init.meta;
    event->related_target = init.related_target != nullptr ? js::Value::object(in.wrap(*init.related_target)) : js::Value::undefined();
    // A button pressed is an activation-triggering input event (HTML §6.4.1).
    if (init.trusted && (type == "mousedown" || type == "pointerdown")) {
        notify_activation(in);
        in.document->note_activation();
    }
    return in.dispatch(*event, in.wrap(target));
}

bool Realm::wheel(dom::Element& target, MouseInit const& init, double delta_x, double delta_y)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* event = in.new_event("WheelEvent", "wheel", true, true);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->composed = true;
    event->client_x = init.client_x;
    event->client_y = init.client_y;
    event->screen_x = init.client_x;
    event->screen_y = init.client_y;
    event->buttons = init.buttons;
    event->ctrl_key = init.ctrl;
    event->shift_key = init.shift;
    event->alt_key = init.alt;
    event->meta_key = init.meta;
    event->delta_x = delta_x;
    event->delta_y = delta_y;
    return in.dispatch(*event, in.wrap(target));
}

std::vector<dom::Element const*> Realm::wheel_listening_elements() const
{
    return { m_internals->wheel_listening.begin(), m_internals->wheel_listening.end() };
}

bool Realm::wheel_listening_everywhere() const { return m_internals->wheel_listening_everywhere > 0; }

namespace {

// An element and its element ancestors, innermost first.
std::vector<dom::Element*> element_chain(dom::Element* element)
{
    std::vector<dom::Element*> chain;
    for (dom::Node* node = element; node != nullptr; node = node->parent()) {
        if (node->is_element())
            chain.push_back(static_cast<dom::Element*>(node));
    }
    return chain;
}

// How many elements two chains share at their outer ends.
std::size_t shared_tail(std::vector<dom::Element*> const& a, std::vector<dom::Element*> const& b)
{
    std::size_t shared = 0;
    while (shared < a.size() && shared < b.size() && a[a.size() - 1 - shared] == b[b.size() - 1 - shared])
        ++shared;
    return shared;
}

int button_bit(int button)
{
    return button == 0 ? 1 : button == 2 ? 2 : button == 1 ? 4 : 0;
}

}

dom::Element* Realm::document_root() const
{
    for (dom::Node* const child : m_internals->document->children()) {
        if (child->is_element())
            return static_cast<dom::Element*>(child);
    }
    return nullptr;
}

void Realm::settle_pointer_capture(MouseInit const& given)
{
    // "Process pending pointer capture" (Pointer Events §4.1.3.2).
    Internals& in = *m_internals;
    if (in.pointer_capture_asked != nullptr && !in.pointer_capture_asked->is_connected())
        in.pointer_capture_asked = nullptr;
    dom::Element* const held = in.pointer_capture;
    dom::Element* const asked = in.pointer_capture_asked;
    if (held == asked)
        return;
    in.pointer_capture = asked;
    MouseInit init = given;
    init.buttons = in.buttons_down;
    init.detail = 0;
    init.pointer = true;
    if (held != nullptr)
        dispatch_mouse_event(held->is_connected() ? static_cast<dom::Node&>(*held) : static_cast<dom::Node&>(*in.document), "lostpointercapture", init);
    if (asked != nullptr)
        dispatch_mouse_event(*asked, "gotpointercapture", init);
}

void Realm::pointer_moved(dom::Element* target, MouseInit const& given, bool moved)
{
    Internals& in = *m_internals;
    settle_pointer_capture(given);
    if (in.pointer_capture != nullptr)
        target = in.pointer_capture;
    dom::Element* const old = in.pointer_target;
    MouseInit init = given;
    init.buttons = in.buttons_down;
    init.detail = 0;
    // How far the pointer came since the last move the page heard of.
    if (moved && target != nullptr) {
        init.movement_x = in.pointer_x < 0 ? 0 : given.client_x - in.pointer_x;
        init.movement_y = in.pointer_y < 0 ? 0 : given.client_y - in.pointer_y;
        in.pointer_x = given.client_x;
        in.pointer_y = given.client_y;
    }
    if (old != target) {
        // What the pointer left and what it entered, innermost first; the
        // elements both chains share at the top are left and entered by
        // neither (UI Events §5.3.1: the enter and leave pairs).
        std::vector<dom::Element*> const left = element_chain(old);
        std::vector<dom::Element*> const entered = element_chain(target);
        std::size_t const shared = shared_tail(left, entered);
        for (bool const pointer : { true, false }) {
            init.pointer = pointer;
            if (old != nullptr) {
                init.related_target = target;
                dispatch_mouse_event(*old, pointer ? "pointerout" : "mouseout", init);
                for (std::size_t i = 0; i + shared < left.size(); ++i)
                    dispatch_mouse_event(*left[i], pointer ? "pointerleave" : "mouseleave", init);
            }
            if (target != nullptr) {
                init.related_target = old;
                dispatch_mouse_event(*target, pointer ? "pointerover" : "mouseover", init);
                for (std::size_t i = entered.size() - shared; i-- > 0;)
                    dispatch_mouse_event(*entered[i], pointer ? "pointerenter" : "mouseenter", init);
            }
        }
        in.pointer_target = target;
        // :hover follows the pointer (selectors-4 §9.2).
        point_at(in, target);
    }
    if (target == nullptr || !moved)
        return;
    init.related_target = nullptr;
    init.pointer = true;
    dispatch_mouse_event(*target, "pointermove", init);
    if (!in.mouse_suppressed) {
        init.pointer = false;
        dispatch_mouse_event(*target, "mousemove", init);
    }
}

bool Realm::pointer_pressed(dom::Element& target, MouseInit const& given)
{
    Internals& in = *m_internals;
    in.buttons_down |= button_bit(given.button);
    in.pressed_target = &target;
    // :active is held while the primary button is (selectors-4 §9.3); a
    // press is no keyboard, so a focus it gives shows no ring.
    if (given.button == 0)
        press_on(in, &target);
    in.keyboard_modality = false;
    // The count a press carries is the click it is about to be (UI Events
    // §5.3.3): one more than the last click, when it is close enough in
    // time and place to count as the same series.
    double const now = in.now();
    bool const same_series = in.last_click_target == &target && now - in.last_click_at <= 500 && std::abs(given.client_x - in.last_click_x) <= 4
        && std::abs(given.client_y - in.last_click_y) <= 4;
    MouseInit init = given;
    init.buttons = in.buttons_down;
    init.detail = same_series ? in.click_count + 1 : 1;
    init.pointer = true;
    light_dismiss_pressed(in, target, static_cast<float>(given.client_x), static_cast<float>(given.client_y));
    in.mouse_suppressed = !dispatch_mouse_event(target, "pointerdown", init);
    if (in.mouse_suppressed)
        return true;
    init.pointer = false;
    return dispatch_mouse_event(target, "mousedown", init);
}

void Realm::pointer_cancelled(MouseInit const& given)
{
    Internals& in = *m_internals;
    dom::Element* const pressed = in.pressed_target;
    in.buttons_down = 0;
    in.pressed_target = nullptr;
    press_on(in, nullptr);
    in.mouse_suppressed = false;
    if (pressed == nullptr || !pressed->is_connected())
        return;
    MouseInit init = given;
    init.buttons = 0;
    init.pointer = true;
    dispatch_mouse_event(in.pointer_capture != nullptr ? *in.pointer_capture : *pressed, "pointercancel", init);
    in.pointer_capture_asked = nullptr;
    settle_pointer_capture(given);
}

PointerRelease Realm::pointer_released(dom::Element* target, MouseInit const& given, bool activate)
{
    Internals& in = *m_internals;
    in.buttons_down &= ~button_bit(given.button);
    if (given.button == 0)
        press_on(in, nullptr);
    settle_pointer_capture(given);
    dom::Element* const captured = in.pointer_capture;
    if (captured != nullptr)
        target = captured;
    dom::Element* const pressed = in.pressed_target;
    PointerRelease result;
    dom::Element* const at = target != nullptr ? target : pressed;
    if (at == nullptr) {
        in.mouse_suppressed = false;
        in.pressed_target = nullptr;
        in.pointer_capture_asked = nullptr;
        settle_pointer_capture(given);
        return result;
    }
    MouseInit init = given;
    init.buttons = in.buttons_down;
    init.detail = in.click_count;
    init.pointer = true;
    if (target != nullptr)
        light_dismiss_released(in, *target, static_cast<float>(given.client_x), static_cast<float>(given.client_y));
    in.pressed_target = nullptr;
    dispatch_mouse_event(*at, "pointerup", init);
    if (in.buttons_down == 0) {
        in.pointer_capture_asked = nullptr;
        settle_pointer_capture(given);
    }
    if (!in.mouse_suppressed) {
        init.pointer = false;
        dispatch_mouse_event(*at, "mouseup", init);
    }
    in.mouse_suppressed = false;
    // The click fires where both the press and the release happened: the
    // nearest ancestor the two elements share (UI Events §5.3.3), the
    // release's own when the pressed one is gone from the tree.
    dom::Element* click_at = at;
    if (pressed != nullptr && target != nullptr && pressed != target && captured == nullptr) {
        std::vector<dom::Element*> const down = element_chain(pressed);
        std::vector<dom::Element*> const up = element_chain(target);
        std::size_t const shared = shared_tail(down, up);
        click_at = shared > 0 ? up[up.size() - shared] : target;
    }
    double const now = in.now();
    bool const same_series = in.last_click_target == click_at && now - in.last_click_at <= 500 && std::abs(given.client_x - in.last_click_x) <= 4
        && std::abs(given.client_y - in.last_click_y) <= 4;
    in.click_count = same_series ? in.click_count + 1 : 1;
    in.last_click_target = click_at;
    in.last_click_at = now;
    in.last_click_x = given.client_x;
    in.last_click_y = given.client_y;
    init.detail = in.click_count;
    init.pointer = true; // click and auxclick are PointerEvents (Pointer Events §5.2.1)
    result.click_target = click_at;
    // (Its listeners may take it out of the page: it is kept to the end.)
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(in.wrap(*click_at)));
    if (given.button == 0) {
        in.reader_click = activate ? std::optional(Internals::ReaderClick { given.ctrl, given.shift }) : std::nullopt;
        if (activate)
            result.proceed = dispatch_with_activation(in, *click_at, true, [&] { return dispatch_mouse_event(*click_at, "click", init); });
        else
            result.proceed = dispatch_mouse_event(*click_at, "click", init);
        if (in.click_count == 2) {
            init.pointer = false;
            dispatch_mouse_event(*click_at, "dblclick", init);
        }
    } else {
        dispatch_mouse_event(*click_at, "auxclick", init);
    }
    return result;
}

bool Realm::dispatch_key_event(dom::Node* target, std::string_view type, KeyInit const& init)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* event = in.new_event("KeyboardEvent", type, true, true);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->composed = true;
    event->key = init.key;
    event->code = init.code;
    event->key_code = init.key_code;
    event->key_location = init.location;
    event->ctrl_key = init.ctrl;
    event->shift_key = init.shift;
    event->alt_key = init.alt;
    event->meta_key = init.meta;
    event->repeat = init.repeat;
    // A key pressed, other than Escape, is an activation-triggering input
    // event (HTML §6.4.1).
    if (type == "keydown" && init.key != "Escape") {
        notify_activation(in);
        in.close_refused = false;
        in.document->note_activation();
    }
    if (type == "keydown")
        in.keyboard_modality = true;
    js::Object* target_object = target ? in.wrap(*target) : in.wrap(*in.document);
    bool const proceed = in.dispatch(*event, target_object);
    // A control that Space presses shows it for as long as the key is down
    // (or until the focus leaves it: Document::set_focused).
    if (init.key == " " && !in.ended) {
        if (type == "keyup") {
            press_on(in, nullptr);
        } else if (type == "keydown" && proceed && !init.ctrl && !init.alt && !init.meta && target && target->is_element() && target->is_connected()
            && &target->document() == in.document && keyboard_activates(static_cast<dom::Element const&>(*target), " ")) {
            press_on(in, static_cast<dom::Element*>(target), false);
        }
    }
    return proceed;
}

bool Realm::close_requested()
{
    Internals& in = *m_internals;
    if (!in.document)
        return false;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    return bindings::close_requested(in);
}

bool Realm::dispatch_input_event(dom::Node& target, std::string_view type, InputInit const& init)
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    js::Interpreter::RealmScope const inside(in.interpreter, in.realm_record);
    js::Interpreter::Roots const roots(in.interpreter);
    bool const input = type == "input" || type == "beforeinput";
    EventObject* event = in.new_event(input ? "InputEvent" : "Event", type, true, type == "beforeinput");
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->composed = input;
    event->data = init.data;
    event->input_type = init.input_type;
    // The edits that carry no text have no data (Input Events §4.1.3's table).
    event->data_null = input && init.data.empty() && init.input_type != "insertText" && init.input_type != "insertCompositionText";
    return in.dispatch(*event, in.wrap(target));
}

// --- The event loop -------------------------------------------------------------------------

namespace {

bool remote_tasks_due(Agent const& agent)
{
    std::lock_guard<std::mutex> const lock(agent.remote_tasks->mutex);
    return !agent.remote_tasks->tasks.empty();
}

}

bool Realm::run_pending()
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    double const now = in.now();
    Agent& agent = in.agent;
    // The workers first: one on this thread has its turn, and what each has
    // for its document is delivered.
    bool workers_ran = !agent.worker_handles.empty() && pump_workers(agent);
    // And what other agents' ports have sent the ports here.
    if (!agent.channel_ports.empty() && pump_channel_ports(agent))
        workers_ran = true;
    // And what other threads have handed this agent: queued as tasks.
    {
        std::deque<std::function<void()>> handed;
        {
            std::lock_guard<std::mutex> const lock(agent.remote_tasks->mutex);
            handed.swap(agent.remote_tasks->tasks);
        }
        for (std::function<void()>& task : handed)
            agent.tasks.push_back(Task { agent.next_sequence++, nullptr, std::move(task) });
    }
    // Only the timers that exist now: one set while running waits for the
    // next pump, so a chain of zero-delay timers cannot hold the host.
    std::uint64_t const cutoff = agent.next_sequence;
    // What a script asked of an ended realm's window never runs.
    std::erase_if(agent.timers, [](Timer const& timer) { return timer.owner->ended; });
    std::erase_if(agent.tasks, [](Task const& task) { return task.owner != nullptr && task.owner->ended; });
    bool ran = workers_ran;
    // SASHFOLD_TRACE_TASKS: a pump that took 50 ms and more, split into its
    // tasks, its timers, the rendering update and the observers.
    static bool const traced_tasks = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_TASKS"); return asked && *asked && *asked != '0'; }();
    using TaskClock = std::chrono::steady_clock;
    struct Spent {
        int count = 0;
        double total = 0;
        double longest = 0;
        void add(TaskClock::time_point from)
        {
            double const ms = std::chrono::duration<double, std::milli>(TaskClock::now() - from).count();
            ++count;
            total += ms;
            longest = std::max(longest, ms);
        }
    } tasks_spent, timers_spent, rendering_spent, observers_spent;
    TaskClock::time_point const pump_started = TaskClock::now();
    // The tasks queued before this pump, oldest first; one a task queues
    // waits for the next pump, like a timer.
    while (!agent.tasks.empty() && agent.tasks.front().sequence < cutoff) {
        TaskClock::time_point const task_started = TaskClock::now();
        std::function<void()> task = std::move(agent.tasks.front().run);
        Internals* const task_owner = agent.tasks.front().owner;
        agent.tasks.pop_front();
        {
            // A task runs in the realm that queued it.
            if (task_owner)
                task_owner->trace("task runs");
            js::Interpreter::RealmScope const inside(agent.interpreter, task_owner ? task_owner->realm_record : nullptr);
            task();
        }
        // A microtask checkpoint follows every task (HTML §8.1.7.3): what
        // another thread handed back enters no realm that would do it on the
        // way out — a module compiled for a worker with nothing else to do
        // resolved its promise, and nobody was told.
        if (!in.interpreter.terminated())
            in.realm.perform_microtask_checkpoint();
        tasks_spent.add(task_started);
        ran = true;
        if (in.interpreter.terminated())
            return ran;
    }
    while (true) {
        std::size_t best = agent.timers.size();
        for (std::size_t i = 0; i < agent.timers.size(); ++i) {
            Timer const& timer = agent.timers[i];
            if (timer.due > now || timer.sequence >= cutoff)
                continue;
            if (best == agent.timers.size() || timer.due < agent.timers[best].due
                || (timer.due == agent.timers[best].due && timer.sequence < agent.timers[best].sequence))
                best = i;
        }
        if (best == agent.timers.size())
            break;
        Timer timer = std::move(agent.timers[best]);
        agent.timers.erase(agent.timers.begin() + static_cast<std::ptrdiff_t>(best));
        // A timer runs as the realm that set it, with that realm's window as
        // `this`.
        Internals& owner = *timer.owner;
        bool const animation_frame = timer.animation_frame;
        js::Interpreter::Roots const roots(agent.interpreter);
        js::Value const callback = agent.interpreter.root(timer.callback->value());
        std::vector<js::Value> arguments;
        for (auto const& argument : timer.arguments)
            arguments.push_back(agent.interpreter.root(argument->value()));
        if (timer.interval >= 0) {
            // Re-armed before it runs, under its own id, so that a
            // clearInterval inside the callback finds it.
            timer.due = unseen_due(agent, now + timer.interval);
            timer.sequence = agent.next_sequence++;
            agent.timers.push_back(std::move(timer));
        }
        TaskClock::time_point const timer_started = TaskClock::now();
        ++owner.stats.timers_fired;
        owner.trace("timer " + std::to_string(timer.id) + " fires at " + std::to_string(static_cast<long>(now)) + " ms");
        ran = true;
        js::Value const owner_window = js::Value::object(owner.window_proxy());
        if (callback.is_string()) {
            owner.realm.run(callback.as_string()->to_utf8(), "<timer>");
        } else if (animation_frame) {
            js::Value const timestamp[1] = { js::Value::number(now - owner.time_origin) };
            owner.call_reporting(callback, owner_window, timestamp, "animation frame");
        } else {
            owner.call_reporting(callback, owner_window, arguments, "timer");
        }
        timers_spent.add(timer_started);
        if (in.interpreter.terminated())
            break;
    }
    // The rendering update, when a frame is due (HTML §8.1.7.3): the
    // animations and their events, then the animation frame callbacks.
    TaskClock::time_point const rendering_started = TaskClock::now();
    if (!in.interpreter.terminated() && run_rendering_update(in, now))
        ran = true;
    rendering_spent.add(rendering_started);
    // The page's share of the rendering update, once the turn's work is
    // done, for its document and every document in its frames (HTML runs
    // these steps for each fully active document of the event loop): what
    // the intersection observers see now — measuring costs nothing when
    // nothing has moved since the last time — and then the resize
    // observers, after the layout that measured them.
    auto const observe = [](auto const& self, Internals& realm) -> bool {
        bool any = false;
        size_placeholder_canvases(realm);
        show_offscreen_canvases(realm);
        realm.fold_world_mutations();
        if (!realm.interpreter.terminated() && realm.update_lazy_frames())
            any = true;
        if (!realm.interpreter.terminated() && update_intersection_observations(realm))
            any = true;
        if (!realm.interpreter.terminated() && update_resize_observations(realm))
            any = true;
        if (!realm.interpreter.terminated())
            update_remembered_sizes(realm);
        if (!realm.interpreter.terminated())
            update_last_tries(realm);
        if (!realm.interpreter.terminated() && snap_after_layout(realm))
            any = true;
        // The focus fixup rule, after the observers (HTML §8.1.7.3).
        if (!realm.interpreter.terminated() && focus_fixup(realm))
            any = true;
        // The observers an extension's scripts made in the page watch the
        // same boxes.
        for (std::unique_ptr<Realm> const& world : realm.worlds) {
            Internals& theirs = world->internals();
            if (!theirs.interpreter.terminated() && update_intersection_observations(theirs))
                any = true;
            if (!theirs.interpreter.terminated() && update_resize_observations(theirs))
                any = true;
        }
        for (ChildFrame& child : realm.child_frames) {
            if (child.realm && self(self, child.realm->internals()))
                any = true;
        }
        return any;
    };
    TaskClock::time_point const observers_started = TaskClock::now();
    for (Internals* const top : top_windows(in)) {
        if (observe(observe, *top))
            ran = true;
    }
    observers_spent.add(observers_started);
    if (traced_tasks) {
        double const pump_ms = std::chrono::duration<double, std::milli>(TaskClock::now() - pump_started).count();
        if (pump_ms >= 50) {
            auto const said = [](Spent const& spent) {
                return std::to_string(spent.count) + " in " + std::to_string(static_cast<long>(spent.total)) + " ms (longest "
                    + std::to_string(static_cast<long>(spent.longest)) + ")";
            };
            std::cerr << "pump " + std::to_string(static_cast<long>(pump_ms)) + " ms: tasks " + said(tasks_spent) + ", timers "
                    + said(timers_spent) + ", rendering " + std::to_string(static_cast<long>(rendering_spent.total))
                    + " ms, observers " + std::to_string(static_cast<long>(observers_spent.total)) + " ms\n";
        }
    }
    // An [autofocus] element waiting takes the focus (HTML §6.6.7).
    if (!in.interpreter.terminated() && flush_autofocus_candidates(in))
        ran = true;
    // An element shown full screen that has left the document takes full
    // screen with it (Fullscreen §4, the removing steps).
    check_fullscreen_element(in);
    return ran;
}

std::optional<double> Realm::next_timer_due() const
{
    // A queued task is due now, and so is a message another agent's port
    // sent, and work another thread handed over.
    if (!m_internals->agent.tasks.empty() || channel_ports_due(m_internals->agent) || remote_tasks_due(m_internals->agent))
        return m_internals->now();
    std::optional<double> due;
    for (Timer const& timer : m_internals->agent.timers) {
        if (!due || timer.due < *due)
            due = timer.due;
    }
    // And what the documents' workers wait for.
    if (!m_internals->agent.worker_handles.empty()) {
        std::optional<double> const workers = workers_next_due(m_internals->agent, m_internals->now());
        if (workers && (!due || *workers < *due))
            due = workers;
    }
    // And the next rendering update, while anything wants one.
    if (std::optional<double> const frame = next_rendering_update(m_internals->agent); frame && (!due || *frame < *due))
        due = frame;
    return due;
}

bool Realm::has_pending_timers() const
{
    return !m_internals->agent.timers.empty() || !m_internals->agent.tasks.empty() || workers_pending(m_internals->agent)
        || channel_ports_due(m_internals->agent) || remote_tasks_due(m_internals->agent) || m_internals->agent.off_thread_jobs->load() > 0
        || next_rendering_update(m_internals->agent).has_value();
}

void Realm::perform_microtask_checkpoint()
{
    Internals& in = *m_internals;
    Internals::HostEntry const host(in.agent);
    if (in.agent.in_checkpoint)
        return;
    in.agent.in_checkpoint = true;
    {
        // The queue is the interpreter's: queueMicrotask callbacks and
        // promise reactions in one order. The Entry accounts the time;
        // its own checkpoint on the way out finds in_checkpoint set.
        Internals::Entry const entry(in);
        // (A reaction is its own function's, not the document's whose script
        // happened to end: the realm of the code running stands in.)
        in.agent.entry_realm = nullptr;
        in.interpreter.run_jobs([&in](js::Value const& thrown) {
            if (in.interpreter.terminated())
                return; // the host stopped the script; nothing to report but the count
            in.report_uncaught(thrown, "microtask");
        });
    }
    in.agent.in_checkpoint = false;
}

// --- Roots ------------------------------------------------------------------------------------

namespace {

void trace_tree(dom::Node const& node, js::Tracer& tracer)
{
    if (node.wrapper)
        tracer.visit(node.wrapper);
    if (node.is_element()) {
        if (dom::Node const* content = static_cast<dom::Element const&>(node).template_content())
            trace_tree(*content, tracer);
        if (dom::ShadowRoot const* const shadow = static_cast<dom::Element const&>(node).shadow_root())
            trace_tree(*shadow, tracer);
    }
    for (dom::Node const* child : node.children())
        trace_tree(*child, tracer);
}

} // namespace

namespace {

// A document's nodes with their text and attributes, near enough.
std::size_t bytes_of(dom::Document const& document)
{
    std::size_t bytes = 0;
    for (std::unique_ptr<dom::Node> const& node : document.owned_nodes()) {
        if (node->type() == dom::NodeType::Element) {
            bytes += sizeof(dom::Element);
            for (dom::Attr const& attribute : static_cast<dom::Element const&>(*node).attributes())
                bytes += sizeof(dom::Attr) + attribute.value.capacity();
        } else if (node->type() == dom::NodeType::Text) {
            bytes += sizeof(dom::Text) + static_cast<dom::Text const&>(*node).data.capacity();
        } else if (node->type() == dom::NodeType::Comment) {
            bytes += sizeof(dom::Comment) + static_cast<dom::Comment const&>(*node).data.capacity();
        } else {
            bytes += sizeof(dom::Node);
        }
    }
    return bytes;
}

}

void Realm::clear_weak_roots()
{
    forget_canvases(*m_internals);
}

std::size_t Realm::bytes_held()
{
    // Counted afresh when a good many nodes have come or gone, and now and
    // then for what was written into those there are.
    Internals& in = *m_internals;
    std::size_t nodes = in.document->owned_nodes().size();
    for (std::unique_ptr<dom::Document> const& document : in.extra_documents)
        nodes += document->owned_nodes().size();
    std::size_t const slack = in.held_nodes / 8 + 1000;
    if (in.held_asked++ % 4 != 0 && nodes <= in.held_nodes + slack && nodes + slack >= in.held_nodes)
        return in.held_bytes;
    in.held_nodes = nodes;
    in.held_bytes = bytes_of(*in.document);
    for (std::unique_ptr<dom::Document> const& document : in.extra_documents)
        in.held_bytes += bytes_of(*document);
    return in.held_bytes;
}

void Realm::trace_roots(js::Tracer& tracer)
{
    Internals& in = *m_internals;
    // The connected tree is one opaque root (ADR 0001 §2).
    trace_tree(*in.document, tracer);
    // A script world keeps every wrapper it has made, for as long as it is.
    for (auto const& [node, wrapper] : in.world_wrappers)
        tracer.visit(wrapper);
    for (ListenerEntry const& entry : in.window_listeners) {
        tracer.visit(entry.listener.callback);
        tracer.visit(entry.listener.signal);
    }
    for (auto const& [type, handler] : in.window_handlers)
        tracer.visit(handler.function);
    tracer.visit(in.current_event);
    tracer.visit(in.history_state);
    tracer.visit(in.history_state_copied);
    tracer.visit(in.location);
    tracer.visit(in.streams);
    tracer.visit(in.stream_primordials);
    tracer.visit(in.active_view_transition);
    for (auto const& [key, object] : in.same_objects)
        tracer.visit(object);
    tracer.visit(in.local_storage_object);
    tracer.visit(in.session_storage_object);
    for (auto const& [name, prototype] : in.prototypes)
        tracer.visit(prototype);
    for (auto const& [iframe, navigable] : in.navigables) {
        tracer.visit(navigable.window_proxy);
        tracer.visit(navigable.opener);
        for (auto const& [name, proxy] : navigable.world_proxies)
            tracer.visit(proxy);
    }
    for (auto const& [name, value] : in.window_values)
        tracer.visit(value);
    for (auto const& [url, source] : in.media_source_urls)
        tracer.visit(source);
    trace_custom_elements(in, tracer);
    for (EventTargetObject* const list : in.media_query_lists)
        tracer.visit(list);
    trace_mutation_observers(in, tracer);
    trace_intersection_observers(in, tracer);
    trace_resize_observers(in, tracer);
    trace_performance(in, tracer);
    trace_broadcast_channels(in, tracer);
    trace_web_locks(in, tracer);
    trace_font_faces(in, tracer);
    trace_animations(in, tracer);
    trace_presenting_media(in, tracer);
    trace_canvases(in, tracer);
    trace_fullscreen(in, tracer);
    trace_notifications(in, tracer);
    trace_media_streams(in, tracer);
    trace_web_authn(in, tracer);
    trace_indexeddb(in, tracer);
    for (auto const& [name, member] : in.cross_origin_members) {
        if (member.value)
            tracer.visit(*member.value);
        if (member.get)
            tracer.visit(*member.get);
        if (member.set)
            tracer.visit(*member.set);
    }
    trace_channel_ports(in.agent, tracer);
    trace_remote_windows(in, tracer);
    // Timers and microtasks hold their callbacks in Persistents, which the
    // heap roots by itself.
}

}
