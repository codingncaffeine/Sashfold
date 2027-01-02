#pragma once

// Private to the bindings: the host object classes and the realm's
// internals the installer files share. Nothing outside src/bindings
// includes this.

#include "dom/Focus.h"
#include "bindings/BlobUrls.h"
#include "bindings/LayoutOracle.h"
#include "bindings/Realm.h"
#include "bindings/SessionHistory.h"
#include "css/Parser.h"
#include "html/Encoding.h"
#include "js/Object.h"
#include "js/Runtime.h"
#include "js/Strings.h"
#include "layout/ScrollSnap.h"
#include "storage/FileSystem.h"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::svg {
class SmilTimeline; // svg/Smil.h
}

namespace sashfold::bindings {

struct FetchOutcome; // Fetching.h

using Args = std::span<js::Value const>;
using Native = std::optional<js::Value>;

// One registration made by addEventListener, or the slot an on<type>
// handler occupies.
struct Listener {
    js::Value callback; // a function, or an object whose handleEvent is called
    std::uint64_t id = 0; // unique in the document, over its script worlds: a dispatch finds it again after the list changed
    bool capture = false;
    bool once = false;
    bool passive = false;
    // The AbortSignal that takes it away again (DOM §2.7): once that has
    // aborted the listener is gone, and its entry goes when next met.
    js::Value signal;
};

struct ListenerEntry {
    std::string type;
    Listener listener;
};
bool listener_aborted(Listener const&);

// An event handler (§8.1.8.1): the function an on<type> property holds,
// or the one compiled from an on<type> content attribute, remembered with
// the attribute text it came from so a changed attribute recompiles.
struct EventHandler {
    js::Value function; // undefined = null handler, or not compiled yet when from_attribute
    std::string source; // the attribute text, when from_attribute
    bool from_attribute = false;
    // A window handler whose attribute sits on a body or frameset element
    // other than the document's body (HTML §8.1.8.2 forwards from every
    // one in the active document): the check of the body's own attribute
    // leaves it alone; the attribute's removal clears it.
    bool from_another_body = false;
    // Where its listener stands among the target's listeners (HTML §8.1.8.1,
    // "activate an event handler"): the listener id it took when a script
    // first set it; 0, first of all, for one compiled from an attribute.
    std::uint64_t position = 0;
};

using HandlerMap = std::unordered_map<std::string, EventHandler>;

// One entry of the custom element registry (CustomElements.cpp): the class
// a page gave a name of its own, and the callbacks the engine owes it.
struct CustomElementDefinition {
    std::string name; // the local name, which is also what the page defined
    js::Value constructor;
    js::Value connected;
    js::Value disconnected;
    js::Value adopted;
    js::Value attribute_changed;
    std::vector<std::string> observed_attributes;
    // What the class's static disabledFeatures turned off (§4.13.3): a
    // shadow root of its own making, and attachInternals().
    bool disable_shadow = false;
    bool disable_internals = false;
    // Its static formAssociated (§4.13.4): its elements take part in forms,
    // and are told of it through the four callbacks read with it.
    bool form_associated = false;
    js::Value form_associated_callback;
    js::Value form_reset;
    js::Value form_disabled;
    js::Value form_state_restore;
    // The elements being upgraded through this definition, innermost last.
    // A null entry is one whose constructor has already taken it.
    std::vector<dom::Element*> construction_stack;
};

// The base of every host object that receives events: its listeners and
// handlers live here, traced by the collector with the object.
class EventTargetObject : public js::Object {
public:
    explicit EventTargetObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::vector<ListenerEntry> listeners;
    HandlerMap handlers;
    void trace(js::Tracer&) override;
    std::size_t size_in_bytes() const override
    {
        return Object::size_in_bytes() + listeners.size() * sizeof(ListenerEntry);
    }
    // DOM's "get the parent" for a target that is no node: the next target
    // on an event's path, or null. An IndexedDB request's is its
    // transaction, and a transaction's its connection.
    virtual js::Object* event_parent() const { return nullptr; }
};

// A node's one wrapper (ADR 0001 §1). It names its realm through the realm's
// record, which outlives the realm: a frame's realm that has ended hands the
// record to the agent's stand-in, so a wrapper made by an ended realm still
// answers, from nothing.
class NodeWrapper final : public EventTargetObject {
public:
    NodeWrapper(js::Object* prototype, js::RealmRecord& record, dom::Node& node);
    ~NodeWrapper() override;
    dom::Node& node() const { return *m_node; }
    Realm& realm() const { return *static_cast<Realm*>(m_record->host_defined); }
    js::RealmRecord* home_realm() const override { return m_record; }
    // A node adopted into another realm's document is that realm's from then on.
    void rehome(js::RealmRecord& record) { m_record = &record; }
    // A frame's realm ending before the heap its wrappers live in lets each go
    // of its node; no native accepts a detached wrapper again.
    void detach()
    {
        m_node = nullptr;
        m_world = nullptr;
    }
    // A wrapper a script world made (Realm::world): the node's wrapper for
    // that world's scripts, kept in the world's own table and not in the
    // node's one slot, which is the page's.
    using WorldTable = std::unordered_map<dom::Node const*, NodeWrapper*>;
    void set_world(WorldTable& table) { m_world = &table; }
    bool of_a_world() const { return m_world != nullptr; }
    bool detached() const { return m_node == nullptr; }
    // The object an attribute of the node's interface declared [SameObject]
    // (WebIDL) returns, by the attribute's name: made the first time it is
    // read, then kept, and traced, for the wrapper's life. Null before then.
    js::Object* same_object(std::string_view attribute) const;
    void keep_same_object(std::string_view attribute, js::Object*);
    void trace(js::Tracer&) override;
    // A form element's own properties (HTML §4.10.3): its controls by
    // number, and by id and name, over its prototype's members
    // ([LegacyOverrideBuiltIns]) and not enumerated; a script writes none of
    // them. Every other node's properties are its own.
    void mark_form() { m_form = true; }
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const&) const override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    bool has_property(js::PropertyKey const&) const override;
    std::optional<bool> set(js::Interpreter&, js::PropertyKey const&, js::Value const& value, js::Value const& receiver) override;
    bool define_own_property(js::PropertyKey const&, js::PropertyDescriptor const&) override;
    bool delete_property(js::PropertyKey const&) override;
    std::vector<js::PropertyKey> own_keys() const override;

    // What a custom element is (HTML §4.13): the definition whose
    // constructor has run over this element, null while it is an ordinary
    // element. The state lives with the wrapper because an upgraded element
    // IS its wrapper — the constructor's own `this` — and the two end
    // together. `custom_failed` marks one whose constructor threw: it is
    // never tried again.
    CustomElementDefinition* custom_definition = nullptr;
    bool custom_failed = false;
    // Its constructor is running over it, as an upgrade (the "precustomized"
    // state): attachInternals() is allowed already.
    bool custom_constructing = false;

private:
    // What a form answers for a key itself; undefined for nothing.
    js::Value form_item(js::PropertyKey const&) const;
    js::RealmRecord* m_record;
    dom::Node* m_node;
    bool m_form = false;
    WorldTable* m_world = nullptr;
    std::vector<std::pair<std::string, js::Object*>> m_same_objects;
};

// An origin (HTML §7.1.1): a tuple of a scheme, a host and a port, or an
// opaque origin, which has no parts and is known by its identity alone — a
// number no other opaque origin in the process has.
struct Origin {
    std::string scheme;
    std::string host; // serialized, IPv6 in brackets
    std::optional<std::uint16_t> port; // absent when the scheme's default
    std::uint64_t opaque_id = 0; // nonzero for an opaque origin
    bool opaque() const { return opaque_id != 0; }
};

// An Event (DOM §2.2) and its subclasses: one C++ class, the interface
// told apart by the prototype and the fields it fills.
class EventObject final : public js::Object {
public:
    explicit EventObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    enum class Phase : std::uint8_t { None = 0, Capturing = 1, AtTarget = 2, Bubbling = 3 };

    // The realm that made it and the interface it is of, and — for an event
    // a listener of another script world is handed — the event it is a
    // view of: an object of that world's own, with that world's prototype,
    // through which the one event is read and acted on (Realm::world). The
    // event keeps the views made of it, one a world.
    js::RealmRecord* made_in = nullptr;
    std::string interface_name;
    EventObject* original = nullptr;
    std::vector<std::pair<js::RealmRecord*, EventObject*>> views;
    // What a view hands out of the event's own values that are another
    // world's objects, copied once for this world: the data, the detail.
    js::Value copied_detail;
    bool detail_copied = false;

    std::string type;
    js::Value target; // an EventTarget, or undefined before dispatch (read as null)
    js::Value current_target;
    // The event's path while it is dispatched (DOM §2.9): the target, what
    // is above it — through the slot a node is assigned to and out of a
    // shadow tree to its host — and the window; fixed when the dispatch
    // begins, whatever its listeners then do to the tree; empty before and
    // after. Each place on it knows the target and the related target as
    // a listener there may see them: a node inside a shadow tree is its
    // host to a listener outside.
    struct PathEntry {
        js::Object* invocation_target = nullptr;
        js::Object* shadow_adjusted_target = nullptr; // null where the event is not at a target
        js::Value related_target;
        bool in_shadow_tree = false;
        bool root_of_closed_tree = false;
        bool slot_in_closed_tree = false;
    };
    std::vector<PathEntry> path;
    js::Value related_target; // MouseEvent, FocusEvent
    js::Value detail_value; // CustomEvent.detail
    Phase phase = Phase::None;
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;
    bool default_prevented = false;
    bool stop_propagation = false;
    bool stop_immediate = false;
    bool is_trusted = false;
    // Fired at a window with its document for a target (DOM §2.9's legacy
    // target override flag): load, pageshow, pagehide, unload, beforeunload.
    bool target_is_document = false;
    bool dispatching = false;
    bool initialized = false;
    bool in_passive_listener = false;
    double time_stamp = 0;
    // UIEvent and below.
    int detail = 0;
    int client_x = 0;
    int client_y = 0;
    int screen_x = 0;
    int screen_y = 0;
    int button = 0;
    int buttons = 0;
    int movement_x = 0; // since the last mousemove (Pointer Lock §4)
    int movement_y = 0;
    bool ctrl_key = false;
    bool shift_key = false;
    bool alt_key = false;
    bool meta_key = false;
    // KeyboardEvent.
    std::string key;
    std::string code;
    int key_code = 0;
    int key_location = 0;
    bool repeat = false;
    // InputEvent: data is null for an edit with none (a deletion, a new
    // paragraph); getTargetRanges() hands out copies of target_ranges, an
    // array of StaticRanges, or an empty array when it is undefined.
    std::string data;
    std::string input_type;
    bool data_null = false;
    bool is_composing = false; // InputEvent, KeyboardEvent: inside an input method's composition
    js::Value target_ranges;
    bool target_ranges_given = false; // a script's own, from the constructor: live ranges, never cleared
    // WheelEvent.
    double delta_x = 0;
    double delta_y = 0;
    // ProgressEvent.
    bool length_computable = false;
    double loaded = 0;
    double total = 0;
    // MessageEvent: the data is detail_value; the origin, the source, the ports.
    std::string origin;
    js::Value source_value;
    js::Value ports;
    // The origin of the document whose window posted the message (HTML
    // §9.3.3), which Origin.from extracts; none for a constructed event.
    std::optional<Origin> sender_origin;
    // ErrorEvent (HTML §8.1.4.3): the error is detail_value.
    bool is_error_event = false;
    // PromiseRejectionEvent (HTML §8.1.7.4): the promise; the reason is detail_value.
    js::Value promise_value;
    // ToggleEvent (HTML §2.6.6): "open" or "closed", before and after.
    std::string old_state;
    std::string new_state;
    // IDBVersionChangeEvent: the versions, the new one null for a deletion.
    double old_version = 0;
    std::optional<double> new_version;
    // AnimationPlaybackEvent: the animation's time and its timeline's, null
    // when unresolved. AnimationEvent and TransitionEvent: the animation's
    // name or the transitioned property, the seconds elapsed, and the
    // generated box (::before) or the empty string for the element.
    std::optional<double> animation_current_time;
    std::optional<double> animation_timeline_time;
    bool animation_progress = false; // the two are percentages of a progress-based timeline
    std::string animation_name;
    double elapsed_time = 0;
    std::string pseudo_element;
    std::string message;
    std::string filename;
    std::uint32_t lineno = 0;
    std::uint32_t colno = 0;
    // CloseEvent (HTML §9.3.4): whether the closing handshake completed and
    // the code; the reason is `message`.
    bool was_clean = false;
    std::uint16_t close_code = 0;
    // The members of the interfaces Events.cpp declares in a table (StorageEvent,
    // PageTransitionEvent, DragEvent...), in the table's order.
    std::vector<js::Value> members;

    void trace(js::Tracer& tracer) override;
};

// A host object over one element, reached through the element's wrapper: the
// wrapper is traced with it, and once the wrapper is detached — its
// document gone with a frame — there is no element to read, and the realm
// answering is the wrapper's, the one its node's document has now.
class ElementBackedObject : public js::Object {
public:
    ElementBackedObject(js::Object* prototype, NodeWrapper* the_wrapper)
        : Object(prototype, Class::Host)
        , wrapper(the_wrapper)
    {
    }
    NodeWrapper* wrapper; // null for a computed style of no element
    dom::Element* element() const
    {
        return wrapper && !wrapper->detached() ? static_cast<dom::Element*>(&wrapper->node()) : nullptr;
    }
    js::RealmRecord* home_realm() const override { return wrapper ? wrapper->home_realm() : nullptr; }
    void trace(js::Tracer&) override;
};

// A DOMTokenList over one attribute of an element (classList, relList).
class TokenListObject final : public ElementBackedObject {
public:
    TokenListObject(js::Object* prototype, NodeWrapper& the_wrapper, std::string the_attribute)
        : ElementBackedObject(prototype, &the_wrapper)
        , attribute(std::move(the_attribute))
    {
        mark_uncacheable();
    }
    std::string attribute;
    Realm::Internals& internals() const;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const&) const override;
};

// The declarations of a CSS rule, as a CSSStyleDeclaration of the rule
// (CSSOM §6.6: its owner rule) reads and writes them; a write is a change
// to the rule's sheet.
class DeclarationStore {
public:
    virtual ~DeclarationStore() = default;
    virtual std::vector<css::Declaration> read() const = 0;
    virtual void write(std::vector<css::Declaration> declarations) = 0;
    // A number that is another whenever the declarations are: what a
    // reader keys by what it worked out from them, so that a script
    // walking a sheet's rules pays for each block once. 0: none is kept,
    // and nothing may be kept by it.
    virtual std::uint64_t stamp() const { return 0; }
};

// A CSSStyleDeclaration: an element's style attribute read and written
// property by property, or — read-only — its computed style, or a rule's
// declarations (`store`, with `owner_rule` its CSSRule).
class StyleDeclarationObject final : public ElementBackedObject {
public:
    StyleDeclarationObject(js::Object* prototype, js::RealmRecord& the_record, NodeWrapper* the_wrapper, bool is_computed)
        : ElementBackedObject(prototype, the_wrapper)
        , record(&the_record)
        , computed(is_computed)
    {
        mark_uncacheable();
    }
    js::RealmRecord* record; // the realm that made it, for a declaration of no element
    bool computed;
    std::shared_ptr<DeclarationStore> store;
    js::Object* owner_rule = nullptr;
    // A computed style asked for one of the element's pseudo-elements
    // (getComputedStyle(element, "::before")): which one, by name, lower
    // case. Empty for the element's own.
    std::string pseudo;
    // An @position-try rule's declarations (CSSPositionTryDescriptors):
    // only the properties a fallback may set are there to read or write.
    bool position_try = false;
    // Whether it has declarations of its own to read and write.
    bool writable() const { return !computed && (store || element()); }
    js::RealmRecord* home_realm() const override { return wrapper ? wrapper->home_realm() : record; }
    Realm::Internals& internals() const;
    // The names item() gives are properties by their index too (WebIDL
    // §3.9, an indexed getter): `0 in style`, Array.prototype.indexOf.
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const&) const override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::optional<bool> set(js::Interpreter&, js::PropertyKey const&, js::Value const&, js::Value const& receiver) override;
    void trace(js::Tracer&) override;

    // What reading the property `name` gives (dashed, lower case).
    std::string value_of(std::string const& name) const;
    // Writing it: the declaration set, or the throw of a computed style.
    std::optional<bool> write(std::string const& name, js::Value const& value);

private:
    // A property of the object or its chain proper (a method, an expando,
    // one of the prototype's attributes).
    bool ordinary_property(js::PropertyKey const&) const;
};

// CSSStyleDeclaration.prototype. The attribute of each property the engine
// supports (CSSOM §6.7.1: camel-cased, webkit-cased for -webkit-, dashed) is
// an accessor pair here, as it is on a browser's prototype, so `in` finds it
// on every style object and none of them has it as its own. There are
// hundreds of names in three spellings, so each pair is made the first time
// its name is looked up rather than all of them with every realm; once made,
// or defined or deleted by a script, the name is an ordinary property.
class StyleDeclarationPrototype final : public js::Object {
public:
    StyleDeclarationPrototype(js::Object* prototype, js::Interpreter& the_interpreter)
        : Object(prototype)
        , interpreter(&the_interpreter)
    {
        mark_uncacheable();
    }
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const&) const override;
    bool define_own_property(js::PropertyKey const&, js::PropertyDescriptor const&) override;
    bool delete_property(js::PropertyKey const&) override;
    // CSSPositionTryDescriptors' prototype: attributes for the properties
    // an @position-try rule accepts alone.
    bool position_try = false;

private:
    js::Interpreter* interpreter;
    // The names whose pair has been made: not made again.
    mutable std::unordered_set<std::string> settled;
};

// element.dataset: the data-* attributes as properties.
class DatasetObject final : public ElementBackedObject {
public:
    DatasetObject(js::Object* prototype, NodeWrapper& the_wrapper)
        : ElementBackedObject(prototype, &the_wrapper)
    {
        mark_uncacheable();
    }
    Realm::Internals& internals() const;
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const&) const override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::optional<bool> set(js::Interpreter&, js::PropertyKey const&, js::Value const&, js::Value const& receiver) override;
    bool delete_property(js::PropertyKey const&) override;
    std::vector<js::PropertyKey> own_keys() const override;
};

// localStorage and sessionStorage: a map of strings, reachable as
// properties too (storage.key = "v"). The area is the host's when it
// gave one (localStorage, per origin, outliving the document), else the
// object's own.
struct StorageListener;
class StorageObject final : public js::Object {
public:
    StorageObject(js::Object* prototype, js::RealmRecord* realm)
        : Object(prototype, Class::Host)
        , m_realm(realm)
    {
        mark_uncacheable();
    }
    js::RealmRecord* home_realm() const override { return m_realm; }
    void trace(js::Tracer&) override;
    void set_backing(StorageArea* area) { m_backing = area; }
    StorageArea* backing() const { return m_backing; }
    StorageArea& area() { return m_backing ? *m_backing : m_own; }
    StorageArea const& area() const { return m_backing ? *m_backing : m_own; }
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const&) const override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::optional<bool> set(js::Interpreter&, js::PropertyKey const&, js::Value const&, js::Value const& receiver) override;
    bool delete_property(js::PropertyKey const&) override;
    std::vector<js::PropertyKey> own_keys() const override;
    std::optional<std::string> find(std::string_view key) const;
    std::size_t length() const;
    std::optional<std::string> key_at(std::size_t index) const;
    // False, with nothing changed, when the area has no room for it.
    bool put_item(std::string key, std::string value);
    bool remove_item(std::string_view key);
    void clear_items();

private:
    std::optional<std::string> shown_as_property(js::PropertyKey const&) const;
    // Makes a change (change_storage) and tells the other documents over this
    // area of it.
    StorageChange change(std::optional<std::string> const& key, std::optional<std::string> const& value);

    js::RealmRecord* m_realm;
    StorageArea* m_backing = nullptr;
    StorageArea m_own;
};

// A URL object (`new URL(…)`) and its searchParams.
class UrlObject final : public js::Object {
public:
    UrlObject(js::Object* prototype, net::Url the_url)
        : Object(prototype, Class::Host)
        , url(std::move(the_url))
    {
    }
    net::Url url;
    js::Object* search_params = nullptr;
    void trace(js::Tracer& tracer) override;
};

class SearchParamsObject final : public js::Object {
public:
    explicit SearchParamsObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    std::vector<std::pair<std::string, std::string>> pairs;
    UrlObject* owner = nullptr; // the URL whose query this list is, when it is one
    void trace(js::Tracer& tracer) override;
};

// A Blob or a File (Binary.cpp): bytes with a type, and a File's name and
// modification time. A File the reader chose (an <input type=file>, a drop)
// is a part of a file on disk: its size known at once, its bytes read when
// something first reads them (File API §4: a snapshot of the file).
class BlobObject final : public js::Object {
public:
    explicit BlobObject(js::Object* prototype)
        : Object(prototype, Class::Host)
    {
    }
    // The bytes, read from the file first when it is one not read yet (a
    // file that changed or went since it was chosen reads as nothing).
    std::vector<std::uint8_t>& bytes();
    std::vector<std::uint8_t> const& bytes() const { return const_cast<BlobObject*>(this)->bytes(); }
    std::uint64_t size() const { return m_on_disk ? m_on_disk->length : m_bytes.size(); }
    // Makes this the part [offset, offset + length) of the file.
    void back_by_file(std::shared_ptr<platform::FileAtHand const> file, std::uint64_t offset, std::uint64_t length);
    // The file and part this is, when it is one not read yet (for a slice of
    // it to be another part of the same file).
    struct OnDisk {
        std::shared_ptr<platform::FileAtHand const> file;
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
    };
    std::optional<OnDisk> const& on_disk() const { return m_on_disk; }
    std::string type;
    bool is_file = false;
    std::string name;
    std::string relative_path; // under the folder that was chosen, if one was
    double last_modified = 0;
    std::size_t size_in_bytes() const override { return sizeof(*this) + m_bytes.capacity(); }
    // Tells the heap of the bytes it has been given since it was made.
    void filled()
    {
        if (js::Heap* const owner = heap())
            owner->grew(m_bytes.capacity());
    }

private:
    std::vector<std::uint8_t> m_bytes;
    std::optional<OnDisk> m_on_disk;
};

// One entry of a form's data set (XHR §5, HTML §4.10.21.4): a name with a
// string, or with a File and the file's name.
struct FormEntry {
    std::string name;
    std::string value; // a string entry
    BlobObject* file = nullptr; // a file entry
    std::string filename;
};
// A FormData's entries, in order; nothing for any other value (Fetch.cpp).
std::optional<std::vector<FormEntry>> form_data_entries(js::Value const&);
// An empty FormData, and the entries one holds.
js::Object* new_form_data(Realm::Internals&);
std::vector<FormEntry>* entries_of_form_data(js::Object&);
// multipart/form-data of a list of entries (HTML §4.10.21.7), and its type.
std::pair<std::vector<std::uint8_t>, std::string> multipart_encode(std::vector<FormEntry> const&, html::Encoding = html::Encoding::Utf8);
// An iterator over a snapshot of these values: the array iterator of a fresh
// array, as Headers and FormData hand out (Fetch.cpp).
Native iterator_of_values(js::Interpreter&, std::span<js::Value const> items);

// An instance of an interface whose state the bindings keep in its
// properties or in the realm — Location, History, Navigator, Screen,
// DOMImplementation, DOMParser, TextEncoder, Attr, MessageChannel,
// AbortController. It is an ordinary object in every internal method, and
// its class is Object, but it is a platform object all the same, which a
// structured clone refuses (HTML §2.7.3) as it does no ordinary object made
// from the same prototype. It names the realm it was made in, which is the
// realm its interface's natives work in when they are called on it.
class PlainPlatformObject final : public js::Object {
public:
    PlainPlatformObject(js::Object* prototype, js::RealmRecord* realm)
        : Object(prototype)
        , m_realm(realm)
    {
    }
    js::RealmRecord* home_realm() const override { return m_realm; }
    void trace(js::Tracer&) override;

private:
    js::RealmRecord* m_realm;
};

// An AbortController (Tasks.cpp): its signal in a slot of its own (DOM
// §3.1), read through the prototype's `signal`, so a page that writes the
// name or walks the controller's own keys finds no signal there.
class AbortControllerObject final : public js::Object {
public:
    AbortControllerObject(js::Object* prototype, js::RealmRecord* realm)
        : Object(prototype)
        , m_realm(realm)
    {
    }
    js::RealmRecord* home_realm() const override { return m_realm; }
    js::Value signal;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(m_realm);
        tracer.visit(signal);
    }

private:
    js::RealmRecord* m_realm;
};

// An AbortSignal (Tasks.cpp): whether it has fired and why.
class AbortSignalObject final : public EventTargetObject {
public:
    explicit AbortSignalObject(js::Object* prototype)
        : EventTargetObject(prototype)
    {
    }
    bool aborted = false;
    js::Value reason; // undefined until aborted
    // A dependent signal (DOM §3.2.3, AbortSignal.any): the sources it
    // follows, held so that they live as long as it does; and on a source,
    // the dependents to abort with it. Both strong: the heap has no weak
    // edge, and a signal is small.
    // Its abort algorithms (DOM §3.2.3 "add"): what the operations that
    // follow it do when it aborts, run before its event. Each holds no
    // heap value, only the native state it stops, and is let go of once the
    // operation it is for is over: a signal may outlive many of them.
    struct AbortAlgorithm {
        std::weak_ptr<void> operation;
        std::function<void()> run;
    };
    std::vector<AbortAlgorithm> abort_algorithms;
    void when_aborted(std::weak_ptr<void> operation, std::function<void()> run)
    {
        std::erase_if(abort_algorithms, [](AbortAlgorithm const& one) { return one.operation.expired(); });
        abort_algorithms.push_back({ std::move(operation), std::move(run) });
    }
    bool dependent = false;
    std::vector<js::Value> sources;
    std::vector<js::Value> dependents;
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(reason);
        for (js::Value const& source : sources)
            tracer.visit(source);
        for (js::Value const& one : dependents)
            tracer.visit(one);
    }
};

// A value serialized for a structured clone (StructuredClone.cpp): records of
// C++ data, and the ports its transfer list detached, which whoever holds
// the message keeps alive.
struct SerializedMessage;
void trace_transferred_ports(js::Tracer&, SerializedMessage const&);

struct Agent;

// The scrolls under way in a document (Scrolling.cpp): those gliding, those
// the reader is making, and what each snapping scroller last came to rest
// on. A null scroller is the page.
struct ScrollMoves {
    enum class Behavior : std::uint8_t { Auto, Instant, Smooth };
    struct Ride {
        dom::Element const* scroller = nullptr;
        double from_x = 0, from_y = 0;
        double to_x = 0, to_y = 0;
        double last_x = 0, last_y = 0; // where the last frame left it
        double started = 0;
        double lasts = 0; // ms
    };
    struct Push {
        dom::Element const* scroller = nullptr;
        double last = 0; // when the reader last moved it
    };
    struct Rest {
        dom::Element const* to[2] = { nullptr, nullptr }; // the boxes it is snapped to, across and down
        double x = 0;
        double y = 0;
        // What scrollsnapchange, and scrollsnapchanging, last named.
        dom::Element const* told[2] = { nullptr, nullptr };
        dom::Element const* changing[2] = { nullptr, nullptr };
        bool block_across = false;
    };
    std::vector<Ride> rides;
    std::vector<Push> pushed;
    std::unordered_map<dom::Element const*, Rest> rests;
    std::vector<dom::Element const*> over; // owed a scrollend
    bool by_script = false; // the host is moving one because this asked it to
    std::uint64_t looked_at = 0; // the realm's mutations, plus one, when the snapping scrollers were last put right
};

// What entangles two MessagePorts that are in two agents — a document's and
// its worker's, each with a heap and perhaps a thread of its own (Tasks.cpp):
// for each end, the messages sent to it that its agent has not taken yet, in
// a form that holds nothing of any heap; whether the end's port has closed,
// or been collected; and how to tell the agent that holds the end that a
// message has come. Behind a lock: it is all the two agents share.
struct PortChannel {
    std::mutex mutex;
    struct End {
        std::deque<std::shared_ptr<SerializedMessage const>> queue;
        std::function<void()> wake; // called outside the lock
        bool closed = false;
        bool away = false; // its port is in another process (Ports.cpp), which is told
    };
    End ends[2];
    std::optional<PortName> name; // once an end of it has been in another process
};
// A message for the port at the other end of a channel, or that this end has
// closed: false when the other port is in this process, and nothing was done.
bool send_to_port_away(std::shared_ptr<PortChannel> const&, int end, std::shared_ptr<SerializedMessage const> const&);
void tell_port_away_closed(std::shared_ptr<PortChannel> const&, int end);
// A message as bytes for another process, with the ends of channels that go
// along: they are that process's from now on. And read back, where what cannot
// go there (a shared memory, a compiled module) is null: a messageerror.
std::vector<std::uint8_t> message_to_wire(SerializedMessage const&, std::vector<PortEnd>& ports);
std::shared_ptr<SerializedMessage const> message_from_wire(std::span<std::uint8_t const>);
// An end of a channel goes to another process, with what its port had not
// taken; and one has come, whose other end may have closed already.
PortEnd port_leaves(std::shared_ptr<PortChannel> const&, int end, std::deque<std::shared_ptr<SerializedMessage const>>& queued);
std::shared_ptr<PortChannel> port_arrives(PortEnd const&, std::deque<std::shared_ptr<SerializedMessage const>> queued, bool other_closed);

// A MessagePort (Tasks.cpp, HTML §9.5.3): the realm it belongs to, named by
// the realm's record as a node's wrapper names it; the port it is entangled
// with — a port of this agent, or an end of a channel to a port of another —
// and its port message queue — every message sent to it and not yet
// delivered, with a task posted for each once the port has started. A port
// transferred is detached, and its queue goes, in order, to the port made for
// it in the receiving realm.
class MessagePortObject final : public EventTargetObject {
public:
    MessagePortObject(js::Object* prototype, js::RealmRecord& the_record)
        : EventTargetObject(prototype)
        , record(&the_record)
    {
    }
    ~MessagePortObject() override;
    Realm& realm() const { return *static_cast<Realm*>(record->host_defined); }
    js::RealmRecord* record;
    MessagePortObject* entangled = nullptr;
    // Entangled with a port of another agent: the channel, which end of it
    // this port is, and the agent whose loop takes this end's messages.
    std::shared_ptr<PortChannel> channel;
    int channel_end = 0;
    Agent* channel_agent = nullptr;
    bool started = false;
    bool closed = false;
    bool detached = false;
    std::deque<std::shared_ptr<SerializedMessage const>> pending;
    void trace(js::Tracer& tracer) override
    {
        EventTargetObject::trace(tracer);
        tracer.visit(record);
        tracer.visit(entangled);
        for (auto const& message : pending)
            trace_transferred_ports(tracer, *message);
    }
};

struct Timer {
    int id = 0;
    double due = 0; // on the hooks' clock
    std::uint64_t sequence = 0; // ties broken by creation order
    double interval = -1; // repeats every so many ms; below zero = once
    bool animation_frame = false; // requestAnimationFrame: the callback takes a timestamp
    std::unique_ptr<js::Persistent> callback; // a function, or a string of source
    std::vector<std::unique_ptr<js::Persistent>> arguments;
    Realm::Internals* owner = nullptr; // the realm that set it
};

// A task queued for the event loop's next turn — a response to deliver, a
// message to post — with the realm that queued it.
struct Task {
    std::uint64_t sequence = 0;
    Realm::Internals* owner = nullptr;
    std::function<void()> run;
};

// An origin as the cross-origin rules compare them (HTML §7.1.1, "same
// origin-domain"): its serialization, "null" for an opaque one; its scheme;
// and the domain document.domain gave its document, if it did.
struct OriginSnapshot {
    std::string serialized;
    std::string scheme;
    std::optional<std::string> domain;
    // Which opaque origin it is; 0 for a tuple origin, and for an opaque one
    // that no other document has been given.
    std::uint64_t opaque_id = 0;
    // The script world the window is of, empty for a page's own: windows of
    // two worlds are never of one origin, whatever their documents'.
    std::string world = {};
};

struct ChildFrame;
struct ScriptedParser;

// A realm's IndexedDB state (IndexedDb.cpp).
struct IdbRealm;

// A dedicated worker as the document that started it holds it (Workers.cpp).
struct WorkerHandle;
struct SharedWorkerEntry;
struct WorkerHandleDeleter {
    void operator()(WorkerHandle*) const;
};
using WorkerHandlePtr = std::unique_ptr<WorkerHandle, WorkerHandleDeleter>;

// One member a window or a location shows a script of another origin (HTML
// §7.2.3.2, CrossOriginProperties): a method, or an accessor with a getter,
// a setter or both.
struct CrossOriginProperty {
    std::string_view name;
    bool method = false;
    bool needs_get = false;
    bool needs_set = false;
    int length = 0; // a method's
};

// An entry of [[CrossOriginPropertyDescriptorMap]] (HTML §7.2.3.1): the
// property one realm was shown for one member of one window or location, so
// that the same realm asking again is shown the same functions.
struct CrossOriginEntry {
    js::RealmRecord* current = nullptr;
    js::RealmRecord* object_realm = nullptr;
    std::string_view name;
    js::PropertyDescriptor descriptor;
};

// What WindowProxy and Location share: every internal method asks first
// whether the script running has the origin of the window behind the object
// (HTML §7.2.3), forwarding to what the object stands for when it does, and
// showing CrossOriginProperties alone when it does not. Both derive from the
// engine's proxy so that the interpreter routes their throwing internal
// methods as it routes a Proxy's; the target stands in as the handler, and
// no trap ever runs.
class CrossOriginObject : public js::ProxyObject {
public:
    CrossOriginObject(js::Object& target, js::RealmRecord& window_realm);
    // The realm of the window behind the object, the one the rules judge.
    js::RealmRecord& record() const { return *m_record; }

    using js::ProxyObject::get_own_property;
    using js::ProxyObject::define_own_property;
    using js::ProxyObject::has_property;
    using js::ProxyObject::delete_property;
    using js::ProxyObject::own_keys;
    // OrdinaryHasProperty (§10.1.7.1) over the internal methods, which throw.
    std::optional<bool> has_property(js::Interpreter&, js::PropertyKey const&) override;
    void trace(js::Tracer&) override;

protected:
    virtual std::span<CrossOriginProperty const> cross_origin_properties() const = 0;
    // A member's property as the window or location was made with it.
    virtual std::optional<js::PropertyDescriptor> original_member(js::Interpreter&, std::string_view name) const = 0;
    // CrossOriginGetOwnPropertyHelper, CrossOriginGet, CrossOriginSet,
    // CrossOriginOwnPropertyKeys and CrossOriginPropertyFallback (HTML
    // §7.2.3.4 to §7.2.3.7).
    std::optional<js::PropertyDescriptor> cross_origin_property(js::Interpreter&, js::PropertyKey const&);
    std::optional<js::Value> cross_origin_get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver);
    std::optional<bool> cross_origin_set(js::Interpreter&, js::PropertyKey const&, js::Value const&, js::Value const& receiver);
    std::vector<js::PropertyKey> cross_origin_keys(js::Interpreter&) const;
    static std::optional<std::optional<js::PropertyDescriptor>> cross_origin_fallback(js::Interpreter&, js::PropertyKey const&);

    js::RealmRecord* m_record;
    std::vector<CrossOriginEntry> m_cross_origin;
};

// The WindowProxy exotic object (HTML §7.2.3.3): what every script holds for
// a window — `window`, `globalThis`, an iframe's contentWindow, a message's
// source. It stands for the window of its frame's current document, the same
// proxy before and after the frame goes on to another, and shows a script of
// another origin that window's frames, by index and by name, and its
// CrossOriginProperties, nothing more.
class WindowProxyObject final : public CrossOriginObject {
public:
    explicit WindowProxyObject(js::RealmRecord& window_realm);
    js::Object& window() const { return *target(); }
    Realm::Internals& internals() const;
    // Its frame has gone on to another document: that document's window.
    void stand_for(js::RealmRecord& window_realm);

    using CrossOriginObject::get_own_property;
    using CrossOriginObject::define_own_property;
    using CrossOriginObject::has_property;
    using CrossOriginObject::delete_property;
    using CrossOriginObject::own_keys;
    std::optional<js::Object*> get_prototype_of(js::Interpreter&) override;
    std::optional<bool> set_prototype_of(js::Interpreter&, js::Object* prototype) override;
    std::optional<bool> is_extensible(js::Interpreter&) override;
    std::optional<bool> prevent_extensions(js::Interpreter&) override;
    std::optional<std::optional<js::PropertyDescriptor>> get_own_property(js::Interpreter&, js::PropertyKey const&) override;
    // Its window's own property is its own, to a script of the window's origin.
    js::Object* stands_for_own_property(js::Interpreter&, js::PropertyKey const&) override;
    js::Object* forwards_named_access(js::Interpreter&) override;
    std::optional<bool> define_own_property(js::Interpreter&, js::PropertyKey const&, js::PropertyDescriptor const&) override;
    std::optional<bool> delete_property(js::Interpreter&, js::PropertyKey const&) override;
    std::optional<std::vector<js::PropertyKey>> own_keys(js::Interpreter&) override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::optional<bool> set(js::Interpreter&, js::PropertyKey const&, js::Value const&, js::Value const& receiver) override;

protected:
    std::span<CrossOriginProperty const> cross_origin_properties() const override;
    std::optional<js::PropertyDescriptor> original_member(js::Interpreter&, std::string_view name) const override;

private:
    // A frame of the window's document by its index: its WindowProxy.
    std::optional<js::PropertyDescriptor> child_window(js::PropertyKey const&) const;
};

// A Location object (HTML §7.10): its members are its own and unforgeable,
// kept on the object it forwards to, and to a script of another origin it is
// exotic the way a WindowProxy is, showing its href setter and replace.
class LocationObject final : public CrossOriginObject {
public:
    LocationObject(js::Object& members, js::RealmRecord& window_realm);

    using CrossOriginObject::get_own_property;
    using CrossOriginObject::define_own_property;
    using CrossOriginObject::has_property;
    using CrossOriginObject::delete_property;
    using CrossOriginObject::own_keys;
    std::optional<js::Object*> get_prototype_of(js::Interpreter&) override;
    std::optional<bool> set_prototype_of(js::Interpreter&, js::Object* prototype) override;
    std::optional<bool> is_extensible(js::Interpreter&) override;
    std::optional<bool> prevent_extensions(js::Interpreter&) override;
    std::optional<std::optional<js::PropertyDescriptor>> get_own_property(js::Interpreter&, js::PropertyKey const&) override;
    std::optional<bool> define_own_property(js::Interpreter&, js::PropertyKey const&, js::PropertyDescriptor const&) override;
    std::optional<bool> delete_property(js::Interpreter&, js::PropertyKey const&) override;
    std::optional<std::vector<js::PropertyKey>> own_keys(js::Interpreter&) override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::optional<bool> set(js::Interpreter&, js::PropertyKey const&, js::Value const&, js::Value const& receiver) override;
    void trace(js::Tracer&) override;

protected:
    std::span<CrossOriginProperty const> cross_origin_properties() const override;
    std::optional<js::PropertyDescriptor> original_member(js::Interpreter&, std::string_view name) const override;

private:
    bool is_default_property(js::PropertyKey const&) const;
    std::vector<js::PropertyKey> m_default_properties; // [[DefaultProperties]]
};

WindowProxyObject* as_window_proxy(js::Value const&);
LocationObject* as_location(js::Value const&);
// IsPlatformObjectSameOrigin (HTML §7.2.3.2): whether the current realm's
// origin is same origin-domain with the origin of a window's realm.
bool is_platform_object_same_origin(js::Interpreter&, js::RealmRecord const& window_realm);
// The SecurityError a script of another origin meets.
std::optional<js::Value> throw_security_error(js::Interpreter&);
// The frames of a window's document that have windows here, in tree order
// (the document-tree child navigables).
std::vector<ChildFrame const*> child_navigables(Realm::Internals const&);
// The WindowProxy of the first of those frames, in tree order, whose target
// name is this one, which must not be empty (HTML §7.2.2.3); null for none.
js::Object* named_child(Realm::Internals&, std::string_view name);
// A Location member behind the object it is called on, as that object's
// window runs it, with the security check unless another origin may call it.
js::NativeFunction::Callback location_member(js::NativeFunction::Callback, bool shown_to_other_origins);
// Puts every member the window's interfaces gave its global object behind
// WebIDL's checks of `this` and HTML's security check, and gives the realm
// its WindowProxy; `language_globals` are the names that were there before.
void install_window_proxy(Realm::Internals&, std::vector<js::PropertyKey> const& language_globals);
void shape_window_member(Realm::Internals&, js::PropertyKey const& key);
// The origin of a realm's document as the cross-origin rules compare it, and
// whether two such origins are same origin-domain (HTML §7.1.1).
OriginSnapshot snapshot_of(Realm::Internals const&);
bool same_origin_domain(OriginSnapshot const&, OriginSnapshot const&);

// An iframe's document with a realm of its own in its page's agent: the
// policy, the document, and the Realm last, so that the Realm ends first;
// what the frame was opened from, as the painter keys its attributes, or the
// URL it navigated to on its own, which no attributes name; whether the
// document is the frame's initial about:blank one (HTML's "is initial
// about:blank"), which a javascript: URL's first run is told by, and whose
// window the frame's first navigation to a document same origin-domain with
// it keeps (HTML §7.5.1); and whether
// that document stands only until the navigation the iframe's src or srcdoc
// names, as it does for such an iframe from its insertion on.
// When a timer a script sets comes due: as asked, or for a page nobody sees
// on the next whole second after that (Agent::seen), so that a tab behind
// another wakes once a second at most, as in the other browsers.
struct Agent;
double unseen_due(Agent const& agent, double due);

struct ChildFrame {
    dom::Element* container = nullptr;
    std::string source;
    bool initial_blank = false;
    bool awaiting_navigation = false;
    bool opened_by_script = false; // document.open() was called on the document there
    std::unique_ptr<net::ContentSecurityPolicy> policy;
    std::unique_ptr<dom::Document> document;
    // What the frame's scripts measure: its document laid out at the size its
    // container has in the layout of the document it is in (Realm.cpp). After
    // the document, before the realm, whose hooks answer from it.
    std::unique_ptr<LayoutOracle> geometry;
    std::unique_ptr<Realm> realm;
    // The frame's document is another site's, in a page of its own in that
    // site's process (FrameDocument::handed): the link to its window, which
    // is what the frame's contentWindow and this window's frames give. The
    // realm is then a stand-in: an empty document of an origin of its own,
    // which keeps the frame's place in everything that walks the frames.
    // When the place goes, whatever way, the link is closed, and the host
    // hears it (opener_link_closes).
    struct Away {
        std::shared_ptr<OpenerLink> link;
        Away() = default;
        Away(Away&& other) noexcept
            : link(std::move(other.link))
        {
        }
        Away& operator=(Away&& other) noexcept
        {
            if (this != &other) {
                end();
                link = std::move(other.link);
            }
            return *this;
        }
        ~Away() { end(); }
        void end();
    };
    Away away;
};
// A frame's window as a script of `asking` is given it.
js::Object* frame_window(Realm::Internals& asking, ChildFrame const& child);
// The topmost window above a document, for a script of `asking`: the page's,
// or for a page that is in another page's frame the tab's page's.
js::Value top_window(Realm::Internals& of, Realm::Internals& asking);

// The sandboxing flags (HTML §7.6.2, "sandboxing flag set") as bits: every
// flag an iframe's sandbox attribute can set, the engine acting on those its
// features reach — scripts, origin, navigation and top-level navigation.
namespace sandboxing {
inline constexpr std::uint32_t navigation = 1U << 0;
inline constexpr std::uint32_t auxiliary_navigation = 1U << 1;
inline constexpr std::uint32_t top_navigation = 1U << 2; // without user activation
inline constexpr std::uint32_t top_navigation_by_user_activation = 1U << 3;
inline constexpr std::uint32_t origin = 1U << 4;
inline constexpr std::uint32_t forms = 1U << 5;
inline constexpr std::uint32_t pointer_lock = 1U << 6;
inline constexpr std::uint32_t scripts = 1U << 7;
inline constexpr std::uint32_t automatic_features = 1U << 8;
inline constexpr std::uint32_t document_domain = 1U << 9;
inline constexpr std::uint32_t propagates_to_auxiliary = 1U << 10;
inline constexpr std::uint32_t modals = 1U << 11;
inline constexpr std::uint32_t orientation_lock = 1U << 12;
inline constexpr std::uint32_t presentation = 1U << 13;
inline constexpr std::uint32_t downloads = 1U << 14;
inline constexpr std::uint32_t custom_protocols_navigation = 1U << 15;
}

// HTML's "parse a sandboxing directive": the flags a sandbox attribute's
// tokens, split on ASCII whitespace and compared ASCII case-insensitively,
// leave set.
std::uint32_t parse_sandboxing_directive(std::string_view tokens);

// A navigation of an iframe's frame, carried out in a task after the script
// that asked: to what the iframe's attributes name when `target` is null (an
// insertion, a changed src or srcdoc), else to `target` (the frame's Location
// set, a reload). The origin of the document that asked, and whether that was
// the frame's own, are what a javascript: URL is checked against. A reload
// opens the frame anew even from attributes that name what it shows.
struct FrameNavigation {
    std::optional<net::Url> target;
    std::shared_ptr<net::PostedForm const> post; // a form posted there
    net::Url initiator_origin;
    std::uint64_t initiator_opaque_origin = 0; // which one, when it is opaque
    bool initiator_is_frame = false;
    bool initial_insertion = false;
    bool reload = false;
    bool in_place = false; // in the place of the frame's own in the history
    bool near_view = false; // a lazy one that waited, and need not any longer
    bool agreed = false; // the document there was asked, and may be left
    std::optional<std::string> referrer; // nothing: the attributes' document's, by their policy
    std::string container_policy; // the iframe's referrerpolicy as it stood when this was asked
};

// What window.open's features ask for (HTML §7.2.2.1; CSSOM View §4.1).
struct WindowFeatures {
    bool noopener = false;
    bool noreferrer = false;
    bool popup = false; // a window with no bars
    std::optional<int> left;
    std::optional<int> top;
    std::optional<int> width;
    std::optional<int> height;
};
WindowFeatures window_features(std::string_view features);

// Whether an iframe's loading attribute asks it to wait until it is near what
// is seen.
bool loads_lazily(dom::Element const& container);

// A window that a script opened in this agent (Auxiliary.cpp).
struct AuxiliaryWindow {
    WindowFeatures features;
    float width = 0;
    float height = 0;
    std::shared_ptr<SessionHistory> session;
    std::uint32_t sandbox_flags = 0; // its opener's, that it inherits
    WindowProxyObject* only_navigator = nullptr; // a sandboxed opener: the one that may navigate it (compared alone)
    bool apart = false; // opened with noopener: found by no name
    bool closing = false;
    net::Url creator_base; // the base URL of its first about:blank document
};

struct OpenedWindow {
    std::optional<net::Url> url;
    std::string name;
    WindowFeatures features;
    std::shared_ptr<net::PostedForm const> post;
    std::string referrer_policy; // the element's that asks, if it has one
};

// How a document comes to a frame, for the frame's history: in place of the
// one there or after it, back at a place it was at before, and what makes it
// again.
struct FrameArrival {
    bool replace = true;
    std::shared_ptr<HistoryPlace> place;
    net::Url url;
    std::shared_ptr<FrameDocument const> made;
    std::shared_ptr<net::PostedForm const> post;
    bool initial_blank = false;
    std::shared_ptr<FrameDocument const> came; // an answer that was late, now that it is here
    std::optional<std::string> referrer; // what the document will say sent the reader there
    std::optional<std::string> container_policy;
};

// The agent a page's documents run in (HTML §8.1.2, the similar-origin
// window agent): the interpreter, whose heap and job queue — the microtask
// queue — its realms share, the event loop's tasks and timers, and how deep
// the host's entries into script go. A page's realm makes one of its own.
struct Agent {
    Realm::Internals* page = nullptr; // whose agent it is
    int leaving = 0; // how deep in the events of documents being left (no window opens then)
    // The ports here that are ends of channels to other agents' ports, which
    // the loop takes the messages of. Before the interpreter, so that it is
    // still here when the heap's last ports go and take themselves off it.
    std::vector<MessagePortObject*> channel_ports;
    // Tells this agent's loop, from any thread, that one of those channels
    // has a message for it; nothing for an agent whose loop needs no telling.
    // Set through set_wake_loop, which hands it to the remote tasks too.
    std::function<void()> wake_loop;
    js::Interpreter interpreter;
    // The MutationObservers with something to watch, whichever of the
    // agent's realms made each and whichever document its nodes are in (DOM
    // §4.3: the observers are the agent's), and whether a delivery of what
    // they are owed is already arranged for the end of this turn
    // (Mutations.cpp). A realm that ends takes the ones it made with it.
    std::vector<js::Object*> mutation_observers;
    // The agent cluster each origin was first given here: a later document of
    // the origin is in the same one, whatever it asks (HTML §7.3.1.1, a
    // browsing context group's historical agent cluster key map).
    std::map<std::string, std::string> cluster_keys;
    // The realm of the innermost entry into script (HTML's entry settings
    // object), whose document the URLs given to a Location are relative to.
    Realm::Internals* entry_realm = nullptr;
    bool mutation_delivery_pending = false;
    // The navigation each form last planned of each window, by its number: an
    // earlier one still waiting does nothing (HTML §4.10.21.3). Compared and
    // never read through: a form or a window that is gone matches nothing.
    std::map<std::pair<dom::Element const*, Realm::Internals const*>, std::uint64_t> planned_submissions;
    // The realms whose documents have slots to tell of a change (DOM
    // §4.2.2.5 "signal a slot change"), each with the flag that says the
    // realm is still here: slotchange fires at every such slot when the
    // observers are next notified.
    std::vector<std::pair<std::weak_ptr<bool>, Realm::Internals*>> slot_signal_realms;
    std::vector<Timer> timers;
    // The rendering update (HTML §8.1.7.3) the agent's documents share:
    // requestAnimationFrame's callbacks in the order asked, each run at the
    // next update with that update's time; the realms whose documents have
    // animations, each with its flag that says it is still here; and when
    // the last update ran, on the hooks' clock. Updates fall on a 60 Hz grid
    // while anything wants one (Animations.cpp).
    struct AnimationFrameCallback {
        int id = 0;
        Realm::Internals* owner = nullptr;
        std::unique_ptr<js::Persistent> callback;
    };
    std::vector<AnimationFrameCallback> animation_frame_callbacks;
    std::vector<std::pair<std::weak_ptr<bool>, Realm::Internals*>> animated_realms;
    // The realms with a scroll under way (Scrolling.cpp).
    std::vector<std::pair<std::weak_ptr<bool>, Realm::Internals*>> scrolling_realms;
    double last_rendering_update = -std::numeric_limits<double>::infinity();
    // Whether the page can be seen, as its host last said (look_at_visibility).
    // One that cannot has no frames to make, as in every browser: its
    // animation frame callbacks wait until it can, its animations move on
    // once a second for their events' sake with no style brought up to date,
    // and the timers its scripts set come due on whole seconds.
    bool seen = true;
    // Run before the timers at the next pump, oldest first, each holding what
    // it needs through Persistents.
    std::deque<Task> tasks;
    int next_timer_id = 1;
    std::uint64_t next_sequence = 1;
    bool in_checkpoint = false;
    int script_depth = 0; // entries from the host in progress
    // The same for the engine-time account: the outermost entry's whole
    // span, its microtasks in, is what the stats are given, once.
    int account_depth = 0;
    // Every entry of the host into any realm here, nested: a frame's realm
    // ends only when this is back at zero.
    int host_depth = 0;
    bool ending = false; // the page's realm is being destroyed
    bool said_out_of_memory = false; // the console has the one line a heap over its ceiling gets
    // The realm that stands in for the realms that have ended: an empty
    // document, no hooks, and tasks and timers that never run. A native of an
    // ended realm that a script still holds answers from it. After the
    // interpreter, so that it ends before it; the frames being closed after
    // it, since their ending hands it their records.
    std::unique_ptr<dom::Document> stand_in_document;
    std::unique_ptr<Realm> stand_in;
    std::vector<ChildFrame> closing;
    // The origin each ended realm had, by its record: a script may still hold
    // that window's WindowProxy or Location, and the cross-origin rules go on
    // judging them by the origin they had rather than the stand-in's.
    std::unordered_map<js::RealmRecord const*, OriginSnapshot> ended_origins;
    BlobUrls blob_urls; // the blob: URLs its documents made
    // The workers the agent's documents have started and not seen end, each
    // owned by its document's realm: what the loop gives a turn to.
    std::vector<WorkerHandle*> worker_handles;
    // The shared workers this agent's documents run on its own thread, when
    // the host gives workers no threads (with threads, WorkerThreads keeps
    // them, for every page): by their key.
    std::unordered_map<std::string, std::weak_ptr<SharedWorkerEntry>> shared_workers;
    // Work another thread hands this agent — an IndexedDB database telling a
    // connection here of a version change, or a request here that its turn
    // has come — taken into the tasks at the next pump. Each closure checks
    // that what it names is still alive.
    // The loop's wake is read under the lock each time a task is handed
    // over, not copied once: whatever holds these tasks may have been made
    // before the agent had a thread to be woken from.
    struct RemoteTasks {
        std::mutex mutex;
        std::deque<std::function<void()>> tasks;
        std::function<void()> wake; // called outside the lock
    };
    std::shared_ptr<RemoteTasks> remote_tasks = std::make_shared<RemoteTasks>();
    // Work handed off this agent's thread (Interpreter::run_off_thread) and
    // not back yet: the loop is not idle while there is any.
    std::shared_ptr<std::atomic<int>> off_thread_jobs = std::make_shared<std::atomic<int>>(0);
    void set_wake_loop(std::function<void()> wake)
    {
        {
            std::lock_guard<std::mutex> const lock(remote_tasks->mutex);
            remote_tasks->wake = wake;
        }
        wake_loop = std::move(wake);
    }
    // What runs once the outermost entry into script has ended and its
    // microtask checkpoint is done: an IndexedDB transaction made in that
    // script becomes inactive here (the "cleanup" of IndexedDB §2.7.1).
    std::vector<std::function<void()>> after_script;
    // IndexedDB's storage for each origin whose realm here has no host to
    // give it one: in memory, shared by the page's frames of that origin and
    // their workers, and ending with the page.
    std::map<std::string, std::shared_ptr<idb::Databases>> indexed_db_storages;
    // And the files of each such origin (FileSystem.cpp).
    std::map<std::string, std::shared_ptr<fs::Storage>> file_storages;
};

// What ties a window a page opened to the page that opened it when each is a
// tab on a thread of its own (Opener.cpp): for each side, the document it
// shows now — its realm, alive while `alive` is, and its agent's remote
// tasks — and what was sent to it before it had one.
struct OpenerLink : std::enable_shared_from_this<OpenerLink> {
    static constexpr int opener_side = 0;
    static constexpr int opened_side = 1;
    // What one side does to the other.
    struct Deed {
        WindowDeed::What what = WindowDeed::What::Message;
        std::shared_ptr<SerializedMessage const> message; // null: one that could not be read
        std::optional<std::string> required;
        std::string origin;
        std::optional<net::Url> url;
        std::string referrer;
    };
    struct End {
        Realm::Internals* realm = nullptr; // touched only on its own thread, by a task
        std::weak_ptr<bool> alive;
        std::weak_ptr<Agent::RemoteTasks> tasks;
        std::deque<Deed> waiting;
        bool away = false; // its page is in another process
        std::function<void(WindowDeed)> says; // of a page that is here, when the other is away
    };
    std::mutex mutex;
    End ends[2];
    std::string opener_origin; // the opener's document's, as it attached
    net::OpenerPolicy opener_policy = net::OpenerPolicy::UnsafeNone;
    std::atomic<bool> closed { false }; // the opened window's tab is gone
    std::atomic<bool> opener_gone { false }; // the opener's tab is gone
    std::atomic<bool> severed { false }; // the two are cut apart: COOP
    std::atomic<bool> disowned { false }; // the opened window has no opener: `opener = null`
    OpenerLinkName name; // of one that is elsewhere, and who tells it there
    std::function<void(bool opened)> closes;
    // The two are a frame and the document that holds it (the opener's side),
    // and not two tabs: the frame's window has a parent and no opener, and
    // no script closes it.
    bool framed = false;
    // Done by a task on the thread of the document `side` shows, with its
    // realm; held until there is one. (The link is whoever calls this's.)
    void send(int side, Deed deed);
    // For the other side's process, when that is another: what `side` says.
    void say(int side, WindowDeed deed);
    void sever();
    void disown();
    // `in` is now the document `side` shows.
    void attach(int side, Realm::Internals& in);

private:
    void hand_over(End& end, int side, Agent::RemoteTasks& tasks, Deed deed);
};

// A document's import map (HTML §8.1.5.2): what its `<script type=importmap>`
// elements say, each key normalized and each map kept longest key first —
// the order "resolve a module specifier" tries them in. An address that
// was no URL is kept as nothing: the specifier is named, to an error.
struct ImportMap {
    using SpecifierMap = std::vector<std::pair<std::string, std::optional<net::Url>>>;
    SpecifierMap imports;
    std::vector<std::pair<std::string, SpecifierMap>> scopes;
};
// "Parse an import map string": nothing, with why, for text that is no
// JSON object or has a member of the wrong kind; each entry dropped on the
// way is a warning.
std::optional<ImportMap> parse_import_map(Realm::Internals&, std::string_view text, net::Url const& base, std::string& error,
    std::vector<std::string>& warnings);
// "Merge existing and new import maps": an earlier rule stands.
void merge_import_map(ImportMap& into, ImportMap&& added, std::vector<std::string>& warnings);
// "Resolve a module specifier" for a script whose base URL is `base`.
std::optional<net::Url> resolve_module_specifier(ImportMap const&, std::string_view specifier, net::Url const& base, std::string& error);

// The remote window of `side` of a link, as this realm shows it, and its
// Location (Opener.cpp); one object each for the realm's life.
js::Value remote_window(Realm::Internals&, std::shared_ptr<OpenerLink> const&, int side);
js::Value remote_location(Realm::Internals&, std::shared_ptr<OpenerLink> const&, int side);
// A top-level document's realm becomes the side its hooks name of each link.
void attach_opener_links(Realm::Internals&);
// What a blob: URL names, for a document that may read it: one made by a page
// of its own agent, or of its own origin, or by the extension whose script asks.
std::shared_ptr<BlobUrls::Entry const> blob_for(Realm::Internals&, std::string const& address);
void trace_remote_windows(Realm::Internals&, js::Tracer&);

struct Realm::Internals {
    Realm& realm;
    // The document the window shows, never null: a frame's goes on to another
    // when the frame's navigation keeps the window.
    dom::Document* document;
    net::Url url;
    HostHooks hooks;
    // Documents scripts made (DOMParser, createHTMLDocument), and a frame's
    // documents its window has gone on from: owned for the realm's life, so
    // no wrapper into them can dangle; and those documents' policies, which a
    // request made under one may still hold.
    std::vector<std::unique_ptr<dom::Document>> extra_documents;
    // What those and the document held when last counted (Realm::bytes_held).
    std::size_t held_bytes = 0;
    std::size_t held_nodes = 0;
    std::size_t held_asked = 0;
    std::vector<std::unique_ptr<net::ContentSecurityPolicy>> retired_policies;
    // The agent this realm runs in, its own: declared after the documents its
    // wrappers point into, so that it ends first.
    std::unique_ptr<Agent> own_agent;
    Agent& agent;
    js::Interpreter& interpreter; // the agent's
    js::RealmRecord* realm_record; // this document's realm in it
    // The URL of this document's origin: its own, or an srcdoc document's
    // parent's.
    net::Url origin_url;
    // The identity of that origin when it is opaque, given the first time it
    // is asked for (document_origin) and kept for the realm's life.
    std::uint64_t opaque_origin_id = 0;
    // The agent cluster this document or worker is in (HTML §8.1.2), and
    // whether its key is an origin's: agent_cluster_of settles both the first
    // time it is asked, and a worker is told its owner's.
    std::string agent_cluster;
    bool origin_keyed = false;
    // The origins of the documents above this one, the nearest first, as they
    // stood when it was made: "null" where the frame's referrer policy hides
    // one (HTML §7.2.4, the internal ancestor origin objects list).
    struct AncestorOrigin {
        std::string text;
        std::uint64_t opaque_id = 0;
    };
    std::vector<AncestorOrigin> ancestor_origins;
    void note_ancestor_origins(std::optional<std::string> const& container_policy = std::nullopt);
    void navigate_to_fragment(net::Url const& target, bool in_place);
    // For a frame's realm, the realm of the document its iframe is in and
    // that iframe; null for a page's.
    Internals* parent_realm = nullptr;
    // The realm that has it among its child_frames, under `frame_element`:
    // the same one for a frame, the desk (Auxiliary.cpp) for a window that a
    // script opened, which has no parent; null for a page's. And what such a
    // window is besides.
    Internals* holder = nullptr;
    std::shared_ptr<AuxiliaryWindow> auxiliary;
    std::shared_ptr<AuxiliaryWindow> new_window; // the desk's: of the one being opened
    bool is_desk = false;
    std::unique_ptr<dom::Document> desk_document; // the page's alone has a desk
    std::unique_ptr<Realm> desk;
    WindowProxyObject* opener_window();
    void set_opener_window(WindowProxyObject*);
    std::string referrer; // document.referrer
    // Whether the page could be seen when its document was last told, and
    // whether it can now: the page's own realm knows for its frames.
    std::optional<bool> told_visible;
    // The document is being left (Realm::unload): it cannot be seen, and
    // nothing its listeners do then navigates, opens a window or asks.
    bool unloading = false;
    bool asked_to_leave = false; // its beforeunload listeners are running
    // Whether document.open() and its like do nothing: the document is being
    // left, or asked whether it may be.
    bool ignores_opens() const { return asked_to_leave || hearing_unload; }
    bool hearing_unload = false; // its pagehide and unload listeners are running
    // The moves through the history that wait (HTML's session history
    // traversal queue), and the step that the first of them counts from.
    std::vector<int> moves_waiting;
    int moves_from = 0;
    // Fires `type` at the window as the browser's own (Realm::
    // dispatch_event), its target the document (DOM's legacy target
    // override).
    void fire_at_window(std::string_view interface, std::string_view type, bool bubbles, bool cancelable);
    void unload_document();
    bool page_unloading() const; // this document, or one it is inside
    bool asks_before_leaving() const;
    // Whether alert() and its like may ask the reader anything (HTML
    // §8.6.1, "cannot show simple dialogs").
    bool may_show_dialogs() const;
    HostHooks::DialogAnswer ask_reader(HostHooks::DialogKind kind, std::string const& message, std::string const& text);
    bool page_visible() const;
    // A script world (Realm::world): a second realm over the same document,
    // for an extension's scripts in the page. `world_of` is the document's
    // own realm, null for a realm that is one; the worlds a document's realm
    // has are its to end, before its frames and its heap. A world has its
    // own global, prototypes and node wrappers (`world_wrappers`, held for
    // as long as the world is) and shares the tree: what its scripts do to
    // a node the page's scripts see done, and neither can reach the other's
    // objects.
    Internals* world_of = nullptr;
    std::string world_name;
    std::vector<std::unique_ptr<Realm>> worlds;
    NodeWrapper::WorldTable world_wrappers;
    Internals& main_world() { return world_of ? *world_of : *this; }
    Internals const& main_world() const { return world_of ? *world_of : *this; }
    // This document as the scripts of `asking` reach it from another one: its
    // own realm for a page's, and for a world's the world of that name over
    // this document, made here the first time one of them asks. A frame has
    // a window for each world, and a script only ever holds its own world's.
    Internals& in_world_of(Internals& asking);
    // The document's address, which is one for all its worlds.
    void take_address(net::Url const& address);
    // Whether `source`, asking to navigate to a javascript: URL, may not: by
    // its page's policy, or by its world's own where it has one.
    bool javascript_url_refused(net::Url const& target);
    // The document's mutation counts are one for all its worlds: what a
    // world's script changed counts for the page (the host restyles, lays
    // out and draws by these counts), and what the page changed counts for
    // each world (its observers measure by them). Called on the document's
    // own realm, wherever the counts are about to be read.
    std::uint64_t folded_mutations = 0;
    std::uint64_t folded_style_mutations = 0;
    void fold_world_mutations();
    // HostHooks::frame_point of the page's own realm, told of one of the
    // frames under this realm.
    void tell_frame(Realm& frame, dom::Element const& container, FramePoint point);
    // The frames whose first, blank document is only there until the
    // document their attributes name arrives: the host is told of that one.
    std::set<dom::Element const*> frames_awaiting;
    // HostHooks::before_scripts, told once.
    bool start_told = false;
    void tell_document_start()
    {
        if (start_told || world_of != nullptr)
            return;
        start_told = true;
        if (hooks.before_scripts)
            hooks.before_scripts();
    }
    // This realm's wrapper of the node if it has made one, without making it.
    js::Object* existing_wrapper(dom::Node& node);
    // A value another world of this document handed over, as this realm's
    // scripts may have it: a node as this realm's wrapper of it, an event as
    // this realm's view, the window as this realm's own, plain data copied;
    // anything else of another world's, null.
    js::Value to_world(js::Value const& value);
    // The same for a value an event holds: what it carries as its data or
    // detail is copied for this world when it is another world's object.
    js::Value to_world_from(js::Value const& value, EventObject& event);
    // The event as this realm's scripts are handed it: itself where this
    // realm made it, else this realm's view of it.
    EventObject* event_view(EventObject& event);
    dom::Element* frame_element = nullptr;
    bool ended = false; // the agent's stand-in: no task or timer of its runs
    // A dedicated worker's realm rather than a window's: the worker's side of
    // itself, which its scope's members reach, and the name it was given.
    // Null for every window's realm.
    WorkerRuntime* worker = nullptr;
    std::string worker_name;
    bool worker_starting = false; // the worker's own script is being run
    // The workers this document started, until each has ended and its last
    // word has been delivered.
    std::vector<WorkerHandlePtr> workers;
    // The WebSockets this document opened (WebSockets.cpp): for each, what
    // ends it when the document unloads — the connection aborted and the
    // object it kept alive let go, on this thread while the heap is whole.
    std::vector<std::function<void()>> websockets;
    // A frame's window whose frame has closed, or has gone on to another
    // document: closed, and with no parent or top (HTML §7.2.2).
    bool discarded = false;
    // Its own frame was taken out of its document: its Location is
    // about:blank from now on.
    bool unshown = false;
    // The domain document.domain gave this document's origin, which the
    // cross-origin rules compare (HTML §7.1.3); none until a script sets it.
    // An about:blank or srcdoc document has its parent's origin itself, not a
    // copy ("determining the origin", HTML §7.4.1), so the two share this: a
    // domain either of them sets is the other's too.
    class OriginDomain {
    public:
        std::string value_or(std::string fallback) const { return m_value->value_or(std::move(fallback)); }
        explicit operator bool() const { return m_value->has_value(); }
        OriginDomain& operator=(std::string value)
        {
            *m_value = std::move(value);
            return *this;
        }
        std::optional<std::string> const& get() const { return *m_value; }
        void share(OriginDomain const& parent) { m_value = parent.m_value; }

    private:
        std::shared_ptr<std::optional<std::string>> m_value = std::make_shared<std::optional<std::string>>();
    };
    OriginDomain domain;
    // A page's navigable's target name (HTML §7.3.1); a frame's is its
    // parent's record of the frame, in `navigables`.
    std::string top_level_target_name;
    // The target name of this window's navigable, which window.name reads and
    // sets; null for a window with none: its realm ended, its frame removed or
    // gone on to another document, or no longer the window its navigable's
    // WindowProxy stands for (HTML §7.2.2, the name getter's steps).
    std::string* navigable_target_name();
    // A frame of this document's target name, as its navigable holds it.
    std::string const* child_target_name(ChildFrame const&) const;
    // This document's sandboxing flags: its iframe's sandbox attribute as it
    // stood when the frame navigated, with the flags of the document that
    // iframe is in (HTML's "determine the creation sandboxing flags"); none
    // for a page's.
    std::uint32_t sandbox_flags = 0;
    // The URL a relative one is parsed against — the document base URL (HTML
    // §2.4.3): the href of the document's first base element that has one,
    // resolved against the fallback base URL, and the fallback itself when
    // there is none. The fallback is the document's own URL, or for an
    // about:srcdoc or about:blank frame document the parent's base URL.
    net::Url const& base_url() const;
    // The same with the queries in the encoding of the element's own document,
    // which one a script made (new Document()) has for itself: UTF-8.
    net::Url base_url_for(dom::Element const& element) const;
    net::Url const& fallback_base_url() const;
    // The base URL as last worked out, and what it was worked out at: the
    // scripts' changes and the base elements the document has been given.
    mutable std::optional<net::Url> base_url_kept;
    mutable std::uint64_t base_url_kept_at = 0;
    mutable std::uint32_t base_url_kept_bases = 0;
    mutable std::optional<net::Url> base_url_encoded; // the document's address, with its encoding for queries
    // The frames of this document that have realms, in the order they were
    // opened; after the agent, so that they end before it.
    std::vector<ChildFrame> child_frames;
    // The navigable of each iframe's frame here, for as long as the iframe
    // stays in the tree: its WindowProxy, following it from document to
    // document, and its target name, the iframe's name attribute when the
    // navigable was made and then what window.name sets. A document the frame
    // goes on to keeps the name (HTML §7.4.1, a document state's navigable
    // target name is its predecessor's); the attribute is not read again.
    struct ChildNavigable {
        WindowProxyObject* window_proxy = nullptr;
        std::string target_name;
        // The same for each script world that has reached the frame.
        std::vector<std::pair<std::string, WindowProxyObject*>> world_proxies = {};
        // Where it has been, and the place it was left at when its document
        // was last shown, to be taken back to in place of what its
        // attributes name.
        std::shared_ptr<NavigableHistory> history = {};
        std::shared_ptr<HistoryPlace> resume = {};
        // The window it is the opener's to say (window.opener), and what a
        // window a script opened is besides; null for a frame.
        WindowProxyObject* opener = nullptr;
        std::shared_ptr<AuxiliaryWindow> auxiliary = {};
    };
    std::unordered_map<dom::Element const*, ChildNavigable> navigables;
    // The window's members another origin may reach, as they were installed
    // (HTML §7.2.3.4): a script replacing one of its own (window.frames = …)
    // does not change what another origin is shown.
    std::unordered_map<std::string_view, js::PropertyDescriptor> cross_origin_members;
    // The window's attributes that hold one object or value, behind their
    // getters (history, navigator, the storages, a script's status).
    std::unordered_map<std::string, js::Value> window_values;
    // The custom element registry: the names a page has defined, in the
    // order it defined them. Held by pointer so that a definition's address
    // stands still while an element it upgraded points at it.
    std::vector<std::shared_ptr<CustomElementDefinition>> custom_element_definitions;
    // Its when-defined promise map (HTML §4.13.4): for each name asked
    // about before it was defined, the promise whenDefined() answered
    // with, which the definition settles with the constructor. Every ask
    // for one name gets the same promise.
    std::unordered_map<std::string, js::PromiseCapability> custom_element_waits;
    // The MediaQueryLists a page made (Window.cpp), whose answers are
    // compared after a change of the media: those with no listener left go
    // when the list is long.
    std::vector<EventTargetObject*> media_query_lists;
    // The media elements' choices of what to load, asked for before the
    // document loaded and maybe still open (Media.cpp).
    std::vector<std::function<void()>> media_choices;
    // What has scrolled since the scroll task last ran (Realm::scrolled): the
    // elements in the order they first moved, and whether the page did.
    std::vector<dom::Element const*> scrolled_elements;
    bool page_scrolled = false;
    bool scroll_task_queued = false;
    ScrollMoves scrolling;
    // What each form-associated custom element was last told (ElementInternals
    // .cpp): its form owner and whether it was disabled, so that a change
    // reaches its formAssociatedCallback and formDisabledCallback once.
    struct FormAssociatedState {
        dom::Element* owner = nullptr;
        bool disabled = false;
    };
    std::unordered_map<dom::Element*, FormAssociatedState> form_associated;
    // The IntersectionObservers with something to watch or to deliver, and
    // what the last update saw, so that an update with nothing moved since
    // costs nothing (Intersection.cpp).
    struct IntersectionState {
        std::vector<js::Object*> observers;
        bool delivery_pending = false;
        bool dirty = false; // a target was added since the last update
        std::uint64_t mutations = 0;
        std::pair<int, int> scroll { 0, 0 };
        float viewport_width = 0;
        float viewport_height = 0;
        double updated_at = -1e300;
    } intersection;
    // The ResizeObservers with something to watch, and what the last update
    // saw (ResizeObserver.cpp).
    struct ResizeObservationState {
        std::vector<js::Object*> observers;
        bool dirty = false; // a target was added, or one was left undelivered
        // One was left undelivered at the rendering update of `frame_at`.
        bool waiting_for_frame = false;
        double frame_at = 0;
        std::uint64_t mutations = 0;
        float viewport_width = 0;
        float viewport_height = 0;
        double updated_at = -1e300;
        // When the last remembered sizes were last taken, and the rendering
        // update they were taken at.
        double remembered_at = -1e300;
        double remembered_frame = -1e300;
    } resize_observation;
    // The document's load as Navigation Timing reports it (Performance.cpp):
    // when each milestone came, in ms from the time origin, 0 until it has.
    struct NavigationTiming {
        double dom_interactive = 0;
        double dom_content_loaded_start = 0;
        double dom_content_loaded_end = 0;
        double dom_complete = 0;
        double load_start = 0;
        double load_end = 0;
    } navigation_timing;
    // The performance timeline (Performance.cpp): the marks and measures a
    // page made, and the observers watching for entries.
    // The BroadcastChannels this realm has open (BroadcastChannel.cpp).
    std::vector<js::Object*> broadcast_channels;
    // The Web Locks this realm holds or waits for (WebLocks.cpp), and what
    // query() calls it.
    std::vector<js::Object*> lock_requests;
    std::string lock_client;
    // The FontFaces in document.fonts, in the order added (FontFace.cpp).
    std::vector<js::Object*> font_faces;
    std::vector<js::Object*> performance_entries;
    std::vector<js::Object*> performance_observers;
    bool performance_delivery_pending = false;
    // The MediaSources URL.createObjectURL has named, by the URL, until it is
    // revoked: what a media element's src is looked up in (Media.cpp).
    std::unordered_map<std::string, js::Object*> media_source_urls;
    // The media elements' states that decode video, while their elements are
    // in the document: whose pictures the host draws (Media.cpp).
    std::vector<js::Object*> presenting_media;
    // The states of the canvases in the document that have been drawn on,
    // whose pictures the host draws (Canvas.cpp), found again from the tree
    // whenever it has changed since `canvases_found_at`.
    std::vector<js::Object*> canvases;
    // The OffscreenCanvases that draw for an element and have been drawn on
    // since that element was last given their picture.
    std::vector<js::Object*> offscreen_canvases_drawn;
    std::uint64_t canvases_found_at = ~std::uint64_t { 0 };
    // How many times document.open() has aborted the document (HTML
    // §8.4.1.2's abort steps): the picture loads queued before it are
    // cancelled with the document's other tasks.
    std::uint64_t document_aborts = 0;
    // The document's list of available images (HTML §4.8.4.3): the pictures
    // that came for images outside the tree, by address and by whether they
    // were asked for with CORS, for as long as an image holds one. Another
    // image given the same address has its picture at once.
    struct AvailablePicture {
        std::weak_ptr<void const> surface;
        std::weak_ptr<void const> straight;
        bool origin_clean = true;
    };
    std::map<std::pair<std::string, std::string>, AvailablePicture> available_pictures;
    // The wrapper of the element shown full screen, if one is (Fullscreen.cpp).
    js::Object* fullscreen_wrapper = nullptr;
    // Notifications.cpp: the requestPermission() calls waiting for the
    // reader's answer — each one's promise's resolver, and the old callback
    // where one was given — and the notifications the host is showing, by
    // the names it gave them.
    struct NotificationAsk {
        js::Value resolve;
        js::Value callback;
    };
    std::vector<NotificationAsk> notification_asks;
    // MediaStream.cpp: the live tracks made here and the PermissionStatus
    // objects (each takes itself out as it goes: only one with listeners is
    // kept by being here); what waits for the page to be seen; whether this
    // document has captured from a camera or a microphone, which is what
    // tells it more of them; the key its groups' names are made with; what
    // the devices were when last looked at; what it is recording; and, for
    // the page's own document, the secret of a page whose host keeps none
    // and how many of its documents are recording.
    std::vector<js::Object*> media_tracks;
    std::vector<js::Object*> permission_statuses;
    std::vector<std::function<void()>> waiting_to_be_seen;
    bool camera_exposed = false;
    bool microphone_exposed = false;
    std::string capture_group_key;
    std::string capture_devices_seen;
    std::string capture_secret;
    CaptureUse capture_use; // this document's own
    // What waits for an answer of the host's, by number (MediaStream.cpp).
    std::map<std::uint64_t, std::shared_ptr<void>> capture_answers;
    std::uint64_t next_capture_answer = 1;
    int capturing[3] = {}; // the page's documents using a camera, a microphone, a screen
    std::map<std::uint64_t, js::Object*> shown_notifications;
    // WebAuthn.cpp: the navigator.credentials.create() and .get() calls that
    // are waiting for a ceremony, by the realm's number for each.
    struct CredentialCall;
    std::map<std::uint64_t, std::shared_ptr<CredentialCall>> credential_calls;
    std::uint64_t next_credential_call = 1;
    // The document's active view transition (css-view-transitions-1 §9),
    // from startViewTransition until it is skipped (Document.cpp).
    js::Object* active_view_transition = nullptr;
    // User activation (HTML §6.4, Activation.cpp): whether the reader has
    // ever acted on this window — a key or a button pressed on its page, or
    // on that of a frame inside it — and when they last did, until something
    // uses that act up.
    bool has_been_active = false;
    std::optional<double> activated_at;
    // The click about to be sent is a script's click().
    bool script_click = false;
    // The page stopped a cancel event since the reader last acted on it: it
    // may not stop the next. And the popover and the dialog the last press
    // landed in.
    bool close_refused = false;
    // A popover is hiding: another may not open from its beforetoggle. The
    // dialog close() is closing, and the one asked whether it may close.
    int popovers_hiding = 0;
    dom::Element* closing_dialog = nullptr;
    dom::Element* asking_dialog = nullptr;
    dom::Element* pressed_popover = nullptr;
    dom::Element* pressed_dialog = nullptr;
    // The pointer over this document (Realm::pointer_moved, pointer_pressed,
    // pointer_released): the element under it, the one the first button
    // went down on, the buttons held, and the last click for the count a
    // click carries. Elements are the document's for its lifetime, so a
    // removed one is still an address; is_connected() says whether it is
    // still in the tree.
    dom::Element* pointer_target = nullptr;
    dom::Element* pressed_target = nullptr;
    // The element the pointer's events go to while a button is held, whatever
    // it is over (Pointer Events §10), and the one a script asked for, which
    // takes its place before the next event.
    dom::Element* pointer_capture = nullptr;
    dom::Element* pointer_capture_asked = nullptr;
    int pointer_x = -1; // where the last move was, for movementX/Y
    int pointer_y = -1;
    int buttons_down = 0;
    // The last click a reader made: where, or nowhere for one from the keyboard.
    std::optional<std::pair<int, int>> click_point;
    // Set for the click about to be sent when it is the reader's own: the
    // keys held with it. (What its listeners click is a script's.)
    struct ReaderClick {
        bool ctrl = false;
        bool shift = false;
    };
    std::optional<ReaderClick> reader_click;
    // A pointerdown canceled suppresses the compatibility mouse events
    // (mousedown, mousemove, mouseup) until the button comes up (Pointer
    // Events §5.2.5); the click still fires.
    bool mouse_suppressed = false;
    // Whether the reader last used the keyboard rather than the pointer: a
    // focus then shows itself (:focus-visible), as Blink and Gecko decide.
    bool keyboard_modality = false;
    int click_count = 0;
    dom::Element* last_click_target = nullptr;
    double last_click_at = 0; // the host's clock, ms
    int last_click_x = 0;
    int last_click_y = 0;
    // The details elements whose toggle event task is queued (HTML §4.11.1,
    // the "details toggle task tracker"), by wrapper — which the task keeps
    // alive until it runs — with the state the event will say they are in.
    struct ToggleTask {
        std::string new_state;
        std::shared_ptr<js::Persistent> source;
    };
    std::unordered_map<js::Object*, ToggleTask> toggle_tasks;
    std::unordered_map<js::Object*, ToggleTask> dialog_toggle_tasks;
    // What scripts hold for this window, its WindowProxy; and whether an
    // object is this window, the proxy or the global object behind it.
    js::Object* window_proxy() const;
    bool is_window(js::Object const*) const;
    // Opens an iframe's document in a realm of its own here, when the host
    // answers for what its attributes name, or for `target`, its mutation
    // count starting past `mutations_from`; and the frame of an iframe, when it
    // has this origin.
    bool open_frame(dom::Element& iframe, std::uint64_t mutations_from = 0,
        std::optional<net::Url> const& target = std::nullopt, net::PostedForm const* post = nullptr);
    // Opens a frame on a document already in hand — the host's answer, an
    // about:blank document, a javascript: URL's result — under the sandboxing
    // flags the iframe navigates with, keyed by `source`: what the iframe's
    // attributes name, or the URL the frame navigated to without them.
    void open_frame_document(dom::Element& iframe, FrameDocument answer, std::string source, std::uint64_t mutations_from, bool initial_blank);
    // Shows that document in the frame's own realm, keeping the window: the
    // initial about:blank document unloads — its frames destroyed, its tasks
    // and timers cleared — and stays alive with no window.
    void reuse_frame_window(ChildFrame& frame, FrameDocument answer, std::string source, std::uint64_t mutations_from,
        std::uint32_t flags, std::string const& type, bool initial_blank);
    // Closes an iframe's frame here: its loop work erased, its window gone
    // at once, its realm ended at the agent's next safe point. A frame that
    // navigates keeps its WindowProxy for the document it opens next.
    void close_frame(dom::Element const& iframe, bool keep_window_proxy = false);
    // The realm of a document in this agent, found from the page down; null
    // for a document none of them owns.
    Internals* realm_of(dom::Document const& document);
    // Adopts a node into a document (DOM §4.2.4), re-homing every wrapper in
    // the subtree to that document's realm; a node leaving a tree closes the
    // frames of the iframes in it.
    void adopt_into(dom::Document& target, dom::Node& node);
    void frames_removed(dom::Node& subtree);
    // HTML §7.4.6.4: the element the URL's fragment indicates becomes the
    // document's target (:target), or none.
    void indicate_fragment();
    // A subtree inserted into a connected tree: each iframe in it navigates,
    // in a task after the script that inserted it, as does an iframe whose
    // src or srcdoc a script changed.
    void frames_inserted(dom::Node& subtree);
    // An iframe of this document as it is inserted by the parser or a script:
    // with nothing to show, its initial about:blank document and that
    // document's load, both before the next line (HTML §4.8.5); with a
    // javascript: URL for its src, the initial about:blank document alone, for
    // the URL to run in. True when that is all the insertion does. And the
    // iframe's load event.
    bool open_blank_frame(dom::Element& iframe);
    void fire_frame_load(dom::Element& iframe);
    // The navigation of each iframe of this document last asked for, by its
    // number: a queued navigation that is no longer the last does nothing, as
    // a later navigation replaces an ongoing one.
    std::unordered_map<dom::Element const*, std::uint64_t> frame_navigations;
    // An iframe's src is the doing of the script that wrote it. For one that
    // a script of another world wrote as a javascript: URL: whether the
    // policy over that world refuses it. For any other the page's decides.
    std::unordered_map<dom::Element const*, bool> sources_judged;
    void judge_source(dom::Element const& iframe);
    bool source_refused(dom::Element const& iframe, net::Url const& script);
    // Where in each image button it was last clicked, CSS px from its corner.
    std::unordered_map<dom::Element const*, std::pair<int, int>> image_clicks;
    // What each dialog was last closed with (HTMLDialogElement.returnValue).
    std::unordered_map<dom::Element const*, std::string> dialog_results;
    void schedule_frame_navigation(dom::Element& iframe, FrameNavigation navigation);
    void navigate_frame(dom::Element& iframe, std::uint64_t number, FrameNavigation const& navigation);
    // What each object and embed of this document represents, once decided
    // (HTML §4.8.6, §4.8.7): a window for a document, an image, the object's
    // fallback content, or nothing; kept only while the element is in the
    // tree. And the update of each asked for last, by its number, as
    // frame_navigations keeps navigations.
    enum class Represents : std::uint8_t { Nothing, Navigable, Image, Fallback };
    std::unordered_map<dom::Element const*, Represents> embedder_states;
    std::unordered_map<dom::Element const*, std::uint64_t> embedder_updates;
    // HTML's "(re)determine what the object element represents" and the embed
    // element's setup steps, in a task after what asked for them: a queued
    // update that is no longer the last does nothing.
    void schedule_embedder_update(dom::Element& element);
    void run_embedder_update(dom::Element& element, std::uint64_t number);
    // The update itself, now: the element's window opened, navigated or
    // closed, and its load or error event fired.
    void update_embedder(dom::Element& element);
    // Whether the element may show nothing of its own: inside a media element,
    // inside an object that is not showing its fallback, or not rendered.
    bool embedder_blocked(dom::Element const& element) const;
    // Runs a javascript: URL in the document of an iframe's frame (HTML's
    // "navigate to a javascript: URL"): a string result replaces the document.
    // Runs what a javascript: URL says in this realm's document, where script
    // may run in it: the string it came to, or nothing.
    std::optional<std::string> evaluate_javascript_url(net::Url const& url);
    void run_javascript_url(dom::Element& iframe, net::Url const& url, FrameNavigation const& navigation);
    // HTML's "Location-object navigate": the document of this realm goes to
    // `url` at the ask of script in `source` — a page's through its host, a
    // frame's as its iframe's navigation, the fragment alone at once; false,
    // navigating nothing, when the sandbox does not let `source` navigate it,
    // which a reload does not ask.
    bool navigate_from_location(net::Url const& url, Internals& source, NavigationManner how = {},
        std::shared_ptr<net::PostedForm const> const& post = nullptr);
    // Holds the agent's host_depth for a public entry of the realm; the last
    // one out ends the frames closed meanwhile.
    // A callback about to be called inside an Entry: the realm it is of is
    // the one entered (HTML's "prepare to run a callback").
    void enter_callback(js::Value const& callback);
    struct HostEntry {
        explicit HostEntry(Agent&);
        ~HostEntry();
        HostEntry(HostEntry const&) = delete;
        HostEntry& operator=(HostEntry const&) = delete;
        Agent& agent;
    };

    // The interfaces, by name: each constructor's prototype object.
    std::unordered_map<std::string, js::Object*> prototypes;
    js::Object* prototype(std::string_view name) const;
    // The groups of interfaces this realm left until something touches
    // what they provide (Realm.cpp), each waiting, being installed, or
    // installed; none for a realm that installed everything as it was made.
    std::vector<std::uint8_t> interface_groups;
    js::Object* deferred_prototype(std::string_view name) const;
    // The window's pass over its members has run (install_window_proxy): a
    // group installed after it shapes the members it adds itself.
    bool window_shaped = false;
    // Which HTML element interface a tag gets.
    std::unordered_map<std::string, std::string> tag_interfaces;

    // The window's own listeners and handlers: the global object is the
    // window, and the interpreter made it, so they live beside it.
    std::vector<ListenerEntry> window_listeners;
    HandlerMap window_handlers;
    // document.designMode (HTML §7.7.2): kept as the page sets it; nothing
    // here edits a page yet, so it changes nothing but what is read back.
    bool design_mode = false;
    // The selection (Selection.cpp): moved on by every change, and whether
    // a selectionchange is queued already.
    std::uint64_t selection_version = 0;
    bool selectionchange_queued = false;
    // The history of the reader's edits (Editing.cpp): a host's markup
    // before and after each step and where the caret stood, newest last.
    struct EditStep {
        dom::Element* host = nullptr;
        std::string before;
        std::string after;
        std::vector<std::uint32_t> caret_before;
        std::vector<std::uint32_t> caret_after;
        bool typing = false; // more typing joins this step
    };
    std::vector<EditStep> undo_steps;
    std::vector<EditStep> redo_steps;
    // execCommand's settings: the element a new paragraph is ("div" or
    // "p"), and whether styles are written as CSS (<span style>) or as the
    // old elements (<font>, <b>).
    std::string default_paragraph_separator = "div";
    bool style_with_css = false;

    // Queues a task on the agent's event loop, as this realm's.
    void post_task(std::function<void()> task);
    // One count for a document's script worlds, kept by the page's: it is the
    // order their listeners run in.
    std::uint64_t next_listener_id = 1;
    // A deferred script, fetched when prepared and run when the parser is
    // done: a classic one by its source, a module by its record.
    struct PendingScript {
        dom::Element* element = nullptr;
        std::string source;
        std::string name;
        js::ModuleRecord* module = nullptr;
    };
    std::vector<PendingScript> deferred_scripts;
    // The external scripts and modules that scripts inserted and that have
    // not run yet, in the order inserted (§4.12.1.1: fetched in parallel,
    // run as soon as they are there — never inside the insertion). They
    // run once no script is running: when the parser's own script that
    // inserted them is done, in a task of their own otherwise, and before
    // the window's load at the latest, which waits for them.
    std::deque<std::function<void()>> inserted_scripts;
    void run_inserted_scripts();
    // Inline modules keyed uniquely in the module map, each with the
    // document's URL as its base; and the credentials mode of the module
    // graph being loaded, which its dependencies inherit.
    std::unordered_map<std::string, net::Url> inline_module_bases;
    int inline_modules = 0;
    bool module_credentials_include = false;
    // The root <script>'s nonce and whether the parser inserted it: the
    // policy judges every fetch of the graph by them.
    std::string module_nonce;
    bool module_parser_inserted = true;
    bool module_hooks_installed = false; // a worker's realm installs them for a module worker
    std::unordered_set<dom::Element const*> started_scripts; // "already started" (§4.12.1)
    html::TreeBuilder* active_parser = nullptr; // set while the parser runs a script
    // The parser document.open() made (HTML §8.4.1, a script-created
    // parser): document.write feeds it and document.close() ends it
    // (Document.cpp). Null when the document has none.
    std::shared_ptr<ScriptedParser> scripted_parser;
    // The ignore-destructive-writes counter (HTML §8.4.3): above zero while
    // a script from a file, or a module, runs — a document.write with no
    // parser to take it would empty the document, and is ignored instead.
    int ignore_destructive_writes = 0;
    // "Active parser was aborted" (§8.4.1): window.stop() ended the
    // document's parse; it is not opened again.
    bool parser_aborted = false;
    // Where the document sends its reader on to by itself, once it has loaded
    // (Refresh.cpp): the header it came with, and whether one was followed.
    std::string refresh_header;
    bool refresh_declared = false;
    void declare_refresh(std::string_view input);
    void meta_refresh(dom::Element const& meta);
    void follow_refreshes();
    // Whether a script has changed the history so often of late that it is not
    // listened to: counted here, and said once on the console.
    bool history_too_busy();
    double history_changes_since = 0;
    int history_changes = 0;
    // The frames whose navigation took the place of the load their attributes
    // asked for: this document's own load does not wait for them.
    std::unordered_set<dom::Element const*> loads_let_go;
    bool load_over = false; // the window's load event has been heard: the document is completely loaded
    // The document is parsed and its load event waits for something still on
    // its way: a late picture, a frame that is loading, or the document a
    // navigation is about to put in this one's place, whose load it then is.
    bool load_owed = false;
    bool load_check_queued = false;
    bool load_stopped = false; // window.stop() came before the load event, which is not fired
    int load_holds = 0; // the late answers waited for
    std::uint64_t load_generation = 0; // whose holds count: a stopped or replaced document's do not
    double answer_late_by = 0; // of the last fetch made on this thread's time
    bool load_held() const;
    // The frames whose loading attribute has them wait until they are near
    // what is seen (HTML §2.5.7), and what each then goes to.
    std::map<dom::Element*, FrameNavigation> lazy_frames;
    bool wait_lazily(dom::Element& iframe, FrameNavigation& navigation);
    bool update_lazy_frames();
    bool near_view(dom::Element const& iframe);
    void resume_lazy_frame(dom::Element& iframe);
    std::uint64_t lazy_mutations = 0;
    std::pair<int, int> lazy_scroll { 0, 0 };
    double lazy_measured_at = -1;
    void finish_load();
    // Something the load waited for is over: it goes on, in a task, if that
    // was the last.
    void load_settled();
    void stop_loading();
    std::string ready_state = "loading";
    // The window's load event has gone out: the document's SMIL clocks run
    // from then, and one made later starts at once.
    bool smil_may_start = false;
    // Autofocus (HTML §6.6.7): an [autofocus] element may be waiting (the
    // parser has added to the tree since the last look, or a script
    // inserted one); once one has been taken, or the reader or a script
    // focused something first, the document's chance has passed.
    // The input method's composition in an editing host (Editing.cpp): the
    // composing text as it now stands in the DOM, and the host's markup and
    // caret from before it began (the one undo step it makes).
    struct Composition {
        dom::Element* host = nullptr;
        dom::Node* node = nullptr; // the text node holding it, or null while empty
        std::uint32_t start = 0;   // code units
        std::string text;
        std::string markup_before;
        std::vector<std::uint32_t> caret_before;
    };
    std::optional<Composition> composition;
    // The drag under way, if one began here (DragDrop.cpp): its store, the
    // element it came from, and what was dragged (a selection, a link).
    struct Drag {
        std::unique_ptr<js::Persistent> store;
        dom::Element* source = nullptr;
        std::string kind; // "selection", "link", "element"
    };
    std::optional<Drag> drag;
    bool autofocus_pending = false;
    bool autofocus_processed = false;
    std::uint64_t autofocus_tree_seen = 0;
    bool autofocus_seen_whole = false; // looked at once the document was complete
    std::unordered_set<dom::Element const*> autofocus_tried;
    // document.contentType: the MIME type the document arrived as, a frame's
    // from its host's answer, whatever the document is shown as.
    std::string document_content_type = "text/html";
    dom::Element* current_script = nullptr;
    js::Value current_event; // window.event
    std::uint64_t mutations = 0;
    // Of those, the ones that reach the page's boxes only through its
    // styles: an animation's or a transition's step, and an attribute that
    // layout does not read itself (Realm.cpp,
    // reaches_layout_through_styles_alone). When every change since the
    // last layout is one of these, the restyle says whether the boxes move.
    std::uint64_t style_mutations = 0;
    // The elements with a wheel listener that may cancel the wheel, one entry
    // per listener, and how many such listeners stand over the whole page
    // (passive: false said on the window, the document, its root or body).
    // While the intersection observers measure: the boxes already found,
    // by element (client_box reads here first). Null otherwise.
    std::unordered_map<dom::Element const*, std::optional<LayoutBox>>* boxes_known = nullptr;
    std::vector<dom::Element*> wheel_listening;
    int wheel_listening_everywhere = 0;
    ScriptStats stats;
    std::vector<std::pair<std::string, std::string>> cookies; // the fallback jar
    // A control's value and checkedness set by script when the host gave no
    // hooks for them (a test, --render): the dirty value, kept apart from
    // the attribute as the specification keeps it.
    std::unordered_map<dom::Element const*, std::string> fallback_values;
    std::unordered_map<dom::Element const*, dom::forms::TextSelection> fallback_selections;
    // A text control the reader has edited since its value was last
    // committed (Realm::edit_text_control), and the value it had before the
    // first of those edits: whether a change event is owed when it loses
    // the focus or Enter is pressed in it.
    dom::Element const* typed_control = nullptr;
    std::string typed_value_before;
    std::unordered_map<dom::Element const*, std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t>> fallback_files;
    // Which version of a file input's files its kept FileList holds.
    std::unordered_map<dom::Element const*, std::uint64_t> files_list_version;
    // Text controls with a selectionchange queued (§4.10.18.6), one each.
    std::unordered_set<dom::Element const*> selectionchange_queued_at;
    std::unordered_map<dom::Element const*, bool> fallback_checked;
    dom::Element const* fallback_focus = nullptr;
    // The sequential focus navigation starting point where the host keeps
    // none (HTML §6.6.3): the element a focus fixup took the focus from;
    // the page's realm keeps it.
    dom::Node const* focus_start = nullptr;
    js::Object* location = nullptr;
    // What the Streams interfaces (Streams.js) hand the engine: bytesStream,
    // isReadableStream, isUnusable, readAll. Null until the script has run,
    // which is when a page first touches a stream (Streams.cpp).
    js::Object* streams = nullptr;
    // The built-ins that script works with, as this realm was born with
    // them: kept from the realm's start, out of any page's reach.
    js::Object* stream_primordials = nullptr;
    bool streams_loading = false; // the script is running now
    bool streams_failed = false; // it ran and did not install; not tried again
    bool web_apis_loaded = false; // WebApis.js has run, or tried to
    // The objects an attribute marked [SameObject] hands out — crypto.subtle,
    // screen.orientation, document.fonts and the rest — made once each and
    // kept here with the realm's roots (see same_object).
    std::unordered_map<std::string, js::Object*> same_objects;
    // The remote windows and locations made for this realm (Opener.cpp).
    struct RemoteWindow {
        std::shared_ptr<OpenerLink> link;
        int side = 0;
        bool location = false;
        js::Object* object = nullptr;
    };
    std::vector<RemoteWindow> remote_windows;
    js::Object* local_storage_object = nullptr;
    js::Object* session_storage_object = nullptr;
    js::Object* history_state_holder = nullptr;
    js::Value history_state;
    js::Object* history_state_copied = nullptr; // in a script world: the document's own state that history_state is a copy of
    // The tab's history, a page's alone; this document's place in it; how many
    // frames the document has made; whether the scroll it was left at is to
    // be put back once it has loaded; how the next frame's document comes.
    std::shared_ptr<SessionHistory> session;
    std::shared_ptr<HistoryPlace> history_place;
    std::size_t frames_made = 0;
    bool scroll_owed = false;
    FrameArrival arriving;
    void open_place(dom::Element& container, std::shared_ptr<HistoryPlace> const& place);
    bool resume_frame(dom::Element& container);
    double time_origin = 0;
    // The realm's side of IndexedDB (IndexedDb.cpp): its origin's storage,
    // and the requests, transactions and connections with work outstanding.
    // Made when a script first reaches indexedDB; ending it closes what the
    // realm had open and undoes what it had not committed.
    std::shared_ptr<IdbRealm> indexed_db;
    bool file_system_loaded = false; // FileSystem.cpp's interfaces are made
    std::vector<std::weak_ptr<fs::Storage::Open>> open_files; // what the realm has open to write

    Internals(Realm& realm, dom::Document& document, net::Url url, HostHooks hooks);
    // A frame's: a realm of its own in its page's agent.
    Internals(Realm& realm, Agent& agent, dom::Document& document, net::Url url, HostHooks hooks);
    // Gives the document what the selectors read of its controls (Realm.cpp).
    void give_document_states();
    std::shared_ptr<StorageListener> storage_listener; // hears of storage changes (Storage.cpp)
    // Lives as long as this; what the document holds of it watches it.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    // fetch() and XMLHttpRequest requests whose network part runs on a
    // loader's thread (perform_fetch_later): what to do with each answer,
    // kept here on the page's thread by number, as it holds the page's
    // objects; the loader's thread carries only the number and the bytes.
    std::unordered_map<std::uint64_t, std::function<void(FetchOutcome)>> fetches_in_flight;
    std::uint64_t next_fetch_in_flight = 1;
    // The bodies of the requests on their way that are to outlive the page
    // (sendBeacon(), fetch() with keepalive): Fetch lets a document have
    // 64 KiB of them at a time.
    std::size_t keepalive_bytes = 0;

    double now() const;
    void console(std::string_view level, std::string_view message) const;
    void trace(std::string_view message) const; // the hooks' trace, when given
    // Reports an uncaught exception: the count, an ErrorEvent at the global
    // object and its onerror, then the console — or, from a worker's scope,
    // the document that started the worker.
    void report_uncaught(js::Value const& thrown, std::string_view where);
    void report_in_realm_of(js::Value const& object, js::Value const& thrown, std::string_view where);
    bool reporting_exception = false; // one thrown meanwhile is not reported the same way

    // The document's Content Security Policy, asked through these: the
    // head's <meta> policies are adopted first each time.
    void adopt_meta_policies();
    net::RequestGuard request_guard(net::ResourceKind kind, std::string nonce = {}, bool parser_inserted = true);
    bool inline_refused(net::InlineKind kind, std::string_view nonce, std::string_view source);
    // eval, Function, a timer's string: refused unless the policy allows
    // 'unsafe-eval'; the message is the EvalError's.
    std::optional<std::string> compile_strings_refusal();
    std::optional<std::string> compile_wasm_refusal();
    // A sandbox without allow-scripts, the iframe's or a sandbox directive's:
    // no script runs at all.
    bool scripts_sandboxed() const;
    // Every entry from the host into script goes through these: the
    // microtask checkpoint on the way out, the time accounted.
    struct Entry {
        explicit Entry(Internals&);
        ~Entry();
        HostEntry host_entry; // first, so that it is the last out
        Internals& internals;
        Internals* outer; // the entry this one is inside
        double started;
        // The host enters this document's realm for the length of the entry.
        js::Interpreter::RealmScope realm_scope;
    };
    // Calls a script function from the host, reporting a throw.
    void call_reporting(js::Value const& callee, js::Value const& this_value, Args arguments, std::string_view where);
    // Calls a callback interface's object (call_callback_interface below) and
    // reports what it throws to the window of the realm the object is from.
    void call_interface_reporting(js::Value const& callback, std::string_view operation, js::Value const& this_value, Args arguments,
        std::string_view where);

    // Wrappers.
    js::Object* wrap(dom::Node&);
    NodeWrapper* wrapper_of(js::Value const&) const; // null unless a node wrapper of this agent, not detached
    js::Object* prototype_for(dom::Node const&) const;

    // Events.
    EventObject* new_event(std::string_view interface, std::string_view type, bool bubbles, bool cancelable);
    // Dispatches `event` at `target` (a node wrapper, the window, or another
    // EventTargetObject); returns whether the default is still allowed.
    bool dispatch(EventObject& event, js::Object* target);
    // The listeners and handlers of a target, for install and dispatch.
    std::vector<ListenerEntry>* listeners_of(js::Object* target);
    HandlerMap* handlers_of(js::Object* target);

    // The scripts.
    // `world` is the extension's world whose script put it here, or null.
    void prepare_script(dom::Element& script, bool from_parser, Internals* world = nullptr);
    // Runs a <script> element inserted by a script (§4.12.1.1 step 1 of the
    // insertion steps): the same preparation, no parser. `inserter` is the
    // world of that script: this one, or an extension's over the document.
    void run_inserted_script(dom::Element& script, Internals& inserter);
    void execute_script(dom::Element& script, std::string const& source, std::string const& name);
    // Module scripts: the map's hooks, the fetch of one module, an
    // element's graph prepared, run, and its evaluation watched.
    void install_module_hooks();
    // The document's import map, and an importmap script element taken
    // into it (§4.12.1.1 "register an import map").
    ImportMap import_map;
    void register_import_map(dom::Element& script);
    std::string inline_module_key();
    net::Url module_base_of(std::string_view referrer_key) const;
    std::optional<std::string> fetch_module_source(std::string const& key, bool include_credentials, std::string& error);
    void prepare_module_script(dom::Element& script, bool from_parser);
    void execute_module(dom::Element& script, js::ModuleRecord& record, std::string const& name);
    // A module worker's script (HTML §10.2.4 "run a worker" for a module
    // script): its graph loaded, linked and evaluated; false, with the error
    // reported, when any of it could not be.
    std::optional<std::string> run_top_level_module(std::string_view source, std::string const& name);
    void install_module_support();
    void watch_module_evaluation(js::Value const& promise, std::string const& name);

    // Strings across the boundary.
    js::Value string(std::string_view utf8) { return js::Value::string(interpreter.string(utf8)); }
    std::optional<std::string> to_utf8(js::Value const&);
    Native throw_dom_exception(std::string_view name, std::string_view message);
    js::Value make_dom_exception(std::string_view name, std::string_view message); // the same, as a value, thrown by nobody
};

// The realm a native was installed by.
inline Realm::Internals& internals_of(js::Interpreter& interpreter)
{
    return static_cast<Realm*>(interpreter.current_realm()->host_defined)->internals();
}

// The realm of the document a WindowProxy stands for now.
inline Realm::Internals& window_behind(WindowProxyObject const& window)
{
    return static_cast<Realm*>(window.record().host_defined)->internals();
}

// The realm an object is from (WebIDL's "associated realm"): a function's own,
// a platform object's, the one a proxy was made in, and for a plain object the
// realm of the constructor it inherits. The current one when nothing says.
js::RealmRecord* associated_realm(js::Interpreter&, js::Object&);
// WebIDL §3.12 "call a user object's operation": the callback itself when it
// is callable, else its method of the operation's name, looked up at every
// call and called on it. What goes wrong is thrown in the object's realm.
Native call_callback_interface(js::Interpreter&, js::Value const& callback, std::string_view operation, js::Value const& this_value, Args);

// Binary data across the interfaces (Binary.cpp).
// The bytes an ArrayBuffer, a typed array or a DataView holds right now —
// empty once detached or out of bounds — or nothing for any other value.
std::optional<std::span<std::uint8_t const>> buffer_source_bytes(js::Value const&);
std::optional<std::span<std::uint8_t const>> buffer_source_bytes_allow_shared(js::Value const&); // an [AllowShared] argument
// The Encoding Standard's UTF-8 encoder: a lone surrogate becomes U+FFFD.
std::string encode_utf8(std::u16string_view);
// A fresh Uint8Array over a copy of the bytes.
Native uint8_array_of(js::Interpreter&, std::span<std::uint8_t const>);
// A promise already settled with the value or the reason.
Native resolved_promise(js::Interpreter&, js::Value const&);
Native rejected_promise(js::Interpreter&, js::Value const& reason);
// A fresh Blob of these bytes and type.
BlobObject* new_blob(Realm::Internals&, std::vector<std::uint8_t> bytes, std::string type);
// AbortSignal (Tasks.cpp): a fresh signal, and aborting one — the flag,
// the reason (an AbortError DOMException when undefined), the event.
AbortSignalObject* new_abort_signal(Realm::Internals&);
void signal_abort(Realm::Internals&, AbortSignalObject&, js::Value const& reason);
// An AbortError DOMException as a value, for a rejection.
js::Value abort_error(Realm::Internals&, std::string_view message);
// Any DOMException as a value: what a promise an interface returns is
// rejected with.
js::Value dom_exception_value(Realm::Internals&, std::string_view name, std::string_view message);
// A promise of the realm's own that nothing settles: what an interface
// answers with when what it waits for never comes here.
Native pending_promise(js::Interpreter&);

// Structured clone (StructuredClone.cpp, HTML §2.7).
// StructuredSerializeWithTransfer in the realm of the call: null with the
// exception pending — a DataCloneError DOMException, or what a getter threw.
// The transfer list's buffers and ports are detached once the whole value
// has serialized. Storage and messages serialize alike while the engine has
// no SharedArrayBuffer.
std::shared_ptr<SerializedMessage const> structured_serialize(Realm::Internals&, js::Value const& value, std::span<js::Value const> transfer,
    Realm::Internals* sender = nullptr);
bool serialized_has_wasm_module(SerializedMessage const&);
// StructuredDeserializeWithTransfer into a realm, with its intrinsics: the
// value, and the transferred values in the transfer list's order, all rooted
// on the interpreter's root stack for the caller's Roots scope; nullopt with
// a DataCloneError pending when a buffer could not be made. A message that
// transferred ports is deserialized once: the ports move with it.
struct Deserialized {
    js::Value value;
    std::vector<js::Value> transferred;
};
std::optional<Deserialized> structured_deserialize(Realm::Internals& target, SerializedMessage const&);
std::vector<MessagePortObject*> transferred_ports(SerializedMessage const&);
// The same for a message on its way to another agent — a worker's, or the
// document's a worker belongs to: serialized, then with every port it
// transfers turned into the end of a channel (Tasks.cpp), so that the message
// holds nothing of this agent's heap and may be read on another thread.
std::shared_ptr<SerializedMessage const> structured_serialize_for_another_agent(Realm::Internals&, js::Value const& value,
    std::span<js::Value const> transfer);
// A message as another agent may hold it: itself when it transfers no port,
// else a copy whose ports are channel ends.
std::shared_ptr<SerializedMessage const> message_for_another_agent(std::shared_ptr<SerializedMessage const> const&);

// Ports across agents (Tasks.cpp). A detached port as the end of a channel
// that travels in its place: the port it was entangled with stays, entangled
// with the channel's other end, and what the port had queued goes along.
struct ChannelEnd {
    std::shared_ptr<PortChannel> channel;
    int end = 0;
};
ChannelEnd channel_end_of(MessagePortObject& detached);
// Entangles a port with an end of a channel, in the agent of the port's realm;
// and lets a port go of its end without closing it, for another to take.
void entangle_with_channel(MessagePortObject&, std::shared_ptr<PortChannel>, int end);
void release_channel_end(MessagePortObject&);
// The loop's part: the messages the agent's channels hold for its ports are
// put on those ports' queues; whether any is waiting; and the ports a
// collection must keep, since only another agent's port can reach them.
bool pump_channel_ports(Agent&);
bool channel_ports_due(Agent const&);
void trace_channel_ports(Agent const&, js::Tracer&);
// A transfer list as WebIDL converts one — a sequence<object>, the transfer
// member of a StructuredSerializeOptions dictionary, or either of them as
// MessagePort.postMessage's overloads take its second argument — each value
// rooted for the caller's Roots scope.
std::optional<std::vector<js::Value>> transfer_sequence(Realm::Internals&, js::Value const&);
std::optional<std::vector<js::Value>> options_transfer(Realm::Internals&, js::Value const& options);
std::optional<std::vector<js::Value>> transfer_or_options(Realm::Internals&, js::Value const& argument);
// window.structuredClone(value, options).
Native structured_clone(js::Interpreter&, js::Value const& this_value, Args);
// A serialized value as bytes that hold nothing of any heap or process, and
// read back: what IndexedDB keeps a record's value as, in memory and in its
// files. Only a value serialized with no transfer list; null when the bytes
// are not one.
std::vector<std::uint8_t> serialized_to_bytes(SerializedMessage const&);
std::shared_ptr<SerializedMessage const> serialized_from_bytes(std::span<std::uint8_t const>);

// The node behind `this`, or a TypeError "Illegal invocation".
std::optional<dom::Node*> this_node(js::Interpreter&, js::Value const& this_value);
std::optional<dom::Element*> this_element(js::Interpreter&, js::Value const& this_value);
std::optional<dom::Document*> this_document(js::Interpreter&, js::Value const& this_value);

// A NodeList (an Array with NodeList.prototype) of these nodes' wrappers.
js::Value node_list(Realm::Internals&, std::vector<dom::Node*> const& nodes);
// Live collections (Collections.cpp, DOM §4.2.10): a NodeList or HTMLCollection
// (`interface` names its prototype) whose members `collect` finds under its
// root, found again when the tree — or, with `attributes`, any attribute —
// changed since. `naming` is what its names answer: nothing (a NodeList),
// the first element of an id or name, a form's controls' RadioNodeList of
// the several that share one, or document.all's collection of them (by name
// only the elements HTML §2.7.2.1 lists). The same_ form is a [SameObject] attribute's,
// kept on the root's wrapper under `key`.
// (A select's options, which a script may also write by number, and the
// chosen ones, which change with the state of the controls.)
enum class Naming : std::uint8_t { None, Elements, Controls, All, Options, Chosen };
using CollectMembers = std::function<void(Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out)>;
js::Value live_collection(Realm::Internals&, dom::Node& root, std::string_view interface, CollectMembers, bool attributes, Naming);
// What one holds now, and the names it answers to.
std::vector<dom::Node*> const& live_members(js::Value const& live);
std::vector<std::string> live_names(js::Value const& live);
js::Value same_live_collection(Realm::Internals&, dom::Node& root, std::string_view key, std::string_view interface, CollectMembers,
    bool attributes, Naming);
// A NodeList's or HTMLCollection's length and item(i) (null past the end),
// live or not; nothing for any other value. namedItem() of a live one.
std::optional<std::size_t> collection_length(js::Value const&);
// What a live collection is found under; null for any other value.
dom::Node* collection_root(js::Value const&);
// options[index] = value: an option put there, the ones before it made, or
// with null the one there removed.
std::optional<bool> set_option_at(Realm::Internals&, dom::Element& select, std::size_t index, js::Value const&);
js::Value collection_item(js::Value const&, std::size_t index);
std::optional<js::Value> collection_named_item(js::Value const&, std::string_view name);

// Generated from idl/ by tools/gen-bindings.cpp (generated/*.gen.cpp): the
// interfaces with their tags, and their reflected attributes.
namespace generated {
void install_html_element_interfaces(Realm::Internals&);
void install_reflected_attributes(Realm::Internals&);
}

// Installers, one per file.
void install_events(Realm::Internals&); // Events.cpp
// StorageEvent, PageTransitionEvent, DragEvent and the other events declared
// by their members, Touch, TouchList, FileList, DataTransfer (Events.cpp).
void install_event_interfaces(Realm::Internals&);
void install_nodes(Realm::Internals&); // Node.cpp
// ARIAMixin on Element, and ariaNotify on Document (Aria.cpp).
void install_aria_mixin(Realm::Internals&, js::Object& element);
// A page's document emptied and parsed anew from `text`, as document.open(),
// write() and close() would: what a javascript: URL's string result does.
void replace_document_text(Realm::Internals& in, std::string_view text);
void install_document_aria_notify(Realm::Internals&, js::Object& document);
// The mixins an interface includes get members of their own on each
// prototype (WebIDL §2.11): a member answers for its own interface's
// objects, so one native cannot be put on two prototypes. ParentNode (DOM
// §4.2.6) for Element, Document and DocumentFragment, the collections by
// name for the first two; HTMLOrSVGElement (HTML §3.2.7) for HTMLElement,
// SVGElement and MathMLElement, nonce and autofocus by hand where the IDL's
// generated reflections do not reach.
void install_parent_node(Realm::Internals&, js::Object& prototype, bool with_collections_by_name); // Node.cpp
void install_html_or_svg_element(Realm::Internals&, js::Object& prototype, bool with_reflected); // HtmlElements.cpp
void install_style(Realm::Internals&); // Style.cpp
void install_cssom(Realm::Internals&); // Cssom.cpp
void install_streams(Realm::Internals&); // Streams.cpp
void keep_streams_for_the_window(Realm::Internals&); // Streams.cpp
// The Streams interfaces' hooks (Streams.cpp): one of them called by name; a
// byte stream over bytes in hand; whether a value is a ReadableStream.
Native call_streams_hook(Realm::Internals&, std::string_view name, std::span<js::Value const> arguments);
Native bytes_stream(Realm::Internals&, std::span<std::uint8_t const> bytes);
bool is_readable_stream(Realm::Internals&, js::Value const&);
void install_window(Realm::Internals&); // Window.cpp
void install_binary(Realm::Internals&); // Binary.cpp: TextEncoder, TextDecoder, Blob, File
void install_fetch(Realm::Internals&); // Fetch.cpp: Headers, Request, Response, FormData, fetch
Native send_beacon(js::Interpreter&, js::Value const& this_value, Args); // Fetch.cpp: navigator.sendBeacon
void install_wasm_streaming(js::Interpreter&, js::Object& webassembly); // Fetch.cpp: WebAssembly.compileStreaming and instantiateStreaming
void install_xhr(Realm::Internals&); // Xhr.cpp: XMLHttpRequest
void install_tasks(Realm::Internals&); // Tasks.cpp: AbortController, AbortSignal, MessageChannel, MessagePort, postMessage
void install_origin(Realm::Internals&); // Origin.cpp: Origin
void install_web_crypto(Realm::Internals&, js::Object& subtle); // WebCrypto.cpp: CryptoKey and SubtleCrypto's operations
void install_file_reader(Realm::Internals&); // FileReader.cpp: FileReader, installed with Blob
// The SVG DOM (SvgElements.cpp): the interfaces under SVGElement, the interface
// of an SVG element by its local name (SVGElement for one not known), and an
// SVG element's client rectangle from its geometry (nullopt for an outermost
// <svg>, which has a layout box, and for anything not in an <svg>).
void install_svg_elements(Realm::Internals&, js::Object& svg_element);
// The group that installs them, SVGAElement among them (an SVG <a> is an
// SVGGraphicsElement).
void install_svg(Realm::Internals&);
std::string_view svg_interface_for(std::string_view local_name);
std::optional<LayoutBox> svg_client_box(Realm::Internals&, dom::Element const&);
void install_ranges(Realm::Internals&); // Range.cpp: AbstractRange, Range, StaticRange
void install_selection(Realm::Internals&); // Selection.cpp: Selection
// The window's Selection object, made at first ask; a change made to the
// selection's range from outside Selection.cpp (an edit); the selection's
// range and which way it was made, false when it has none.
js::Value selection_of(Realm::Internals&);
void note_selection_changed(Realm::Internals&);
bool selection_range(Realm::Internals&, dom::Range*& range, bool& backward);
// Editing.cpp: execCommand and the queryCommand family on Document.
void install_editing(Realm::Internals&, js::Object& document_prototype);
void install_traversal(Realm::Internals&); // Traversal.cpp: NodeFilter, TreeWalker, NodeIterator
void install_workers(Realm::Internals&); // Workers.cpp: Worker, for a window's realm
void install_media(Realm::Internals&); // Media.cpp: HTMLMediaElement, TimeRanges, MediaError, MediaSource, SourceBuffer
void install_webaudio(Realm::Internals&); // WebAudio.cpp: the Web Audio API
// IndexedDb.cpp: indexedDB and the IDB* interfaces, for a window and a
// worker's scope alike; and the objects with work outstanding, for the
// collector.
void install_indexeddb(Realm::Internals&);
void trace_indexeddb(Realm::Internals const&, js::Tracer&);
// The storage a realm's indexedDB uses — null at an opaque origin — which
// the workers it starts are handed.
std::shared_ptr<idb::Databases> indexeddb_databases(Realm::Internals&);
// The File System Standard (FileSystem.cpp): its interfaces, promised in a
// secure context; the realm's origin's files, null where the origin is
// opaque; what navigator.storage.getDirectory() answers; and the realm's end.
void install_file_system(Realm::Internals&);
std::shared_ptr<fs::Storage> file_storage(Realm::Internals&);
Native origin_directory(Realm::Internals&);
void close_files(Realm::Internals&);
// A FileSystemHandle in a message or a database: whose it is and its path,
// each name after a '/'. Made again in another origin it is nothing.
struct FileSystemHandleCopy {
    std::string origin;
    std::string path;
    bool file = false;
};
std::optional<FileSystemHandleCopy> file_system_handle_copy(Realm::Internals&, js::Object const&);
std::optional<js::Value> file_system_handle_from_copy(Realm::Internals&, FileSystemHandleCopy const&);
// Whether the realm is a dedicated worker's (Workers.cpp).
bool in_dedicated_worker(Realm::Internals const&);
// Whether the realm is a secure context, as isSecureContext says it (Window.cpp).
bool secure_context(Realm::Internals const&);
// The tab's history, and a document's navigable's part of it (History.cpp).
SessionHistory& session_of(Realm::Internals&);
NavigableHistory* navigable_history(Realm::Internals&);
void begin_page_history(Realm::Internals&);
// The document's own move to another address or state, after its place or in
// it (HTML's URL and history update steps, and a move to a fragment).
void change_history(Realm::Internals&, net::Url const& url, std::shared_ptr<SerializedMessage const> state, bool push, bool tell = true);
void fire_popstate(Realm::Internals&);
void queue_hashchange(Realm::Internals&, std::string old_url, std::string new_url);
bool go_to_step(Realm::Internals& page, int step);
void traverse_history(Realm::Internals& source, int delta);
// Whether the sandbox of `source`'s document lets it navigate `target`.
bool allowed_by_sandboxing(Realm::Internals const& source, Realm::Internals const& target);
// Windows a script opens in this agent (Auxiliary.cpp): opens one, null for
// none; closes one at the ask of `source`'s script, false for a window that is
// no such; and gives one another size.
Realm::Internals* open_auxiliary_window(Realm::Internals& source, OpenedWindow const&);
bool close_auxiliary_window(Realm::Internals&, Realm::Internals& source);
void size_auxiliary_window(Realm::Internals&, std::optional<float> width, std::optional<float> height);
// The agent's top-level windows, the page's first; and whether a window may be
// found by its name from another tree of them.
std::vector<Realm::Internals*> top_windows(Realm::Internals&);
bool familiar_with(Realm::Internals& asking, Realm::Internals& window);
// What a document tells `target` it was sent from: empty for nothing.
std::string referrer_for(Realm::Internals& from, net::Url const& target, std::string_view element_policy = {});
// A frame's part: as it is made, as it goes, and as a document comes to it.
void begin_frame_history(Realm::Internals&, dom::Element const& container);
void end_frame_history(Realm::Internals&, dom::Element const& container);
void commit_frame_place(Realm::Internals&, dom::Element const& container, Realm::Internals& window, FrameArrival const& arrival);
// The key of the agent cluster `in` is in: the site of its origin, or the
// origin itself for an opaque one, an isolated page's, and one whose first
// document in this browsing context group asked for it (Origin-Agent-Cluster).
std::string const& agent_cluster_of(Realm::Internals& in);
// DOMStringList (HTML §2.7.6): the interface, made once, and a list of it.
void install_dom_string_list(Realm::Internals&);
js::Value string_list(Realm::Internals&, std::vector<std::u16string> items);

void install_geometry(Realm::Internals&); // Geometry.cpp: DOMPointReadOnly, DOMPoint, DOMMatrixReadOnly, DOMMatrix
// Canvas.cpp: HTMLCanvasElement's contexts, CanvasRenderingContext2D,
// CanvasGradient, CanvasPattern, Path2D, TextMetrics, ImageData, ImageBitmap
// and createImageBitmap.
void install_canvas(Realm::Internals&);
// A canvas's width or height attribute was set, changed or removed: its
// bitmap is made again at the new size, transparent black, and its context
// reset (HTML §4.12.5).
void canvas_size_changed(Realm::Internals&, dom::Element&);
// The pictures the document's canvases show now, for the host (with the
// video frames: Realm::video_frames), and the states kept for them.
std::vector<VideoFrame> canvas_frames(Realm::Internals&);
void trace_canvases(Realm::Internals const&, js::Tracer&);
void forget_canvases(Realm::Internals&);
// An <img>'s src was set, changed or removed: one the host does not fetch
// (one out of the document, or any when the host fetches no pictures) is
// fetched and decoded by the realm in a task, which fires its load or error
// event (Canvas.cpp, whose drawImage draws the same picture).
void image_source_changed(Realm::Internals&, dom::Element&);
// The pictures of the images the parser made, where no host loads them: had,
// and their events fired, before the window's load.
void load_parsed_images(Realm::Internals&);
// The viewport as media queries and image source sets see it, in device px
// (Window.cpp).
css::MediaContext media_context(Realm::Internals&);
// Whether the realm's own fetch of an <img>'s picture (above) is under way,
// and the size of the picture it had, once it has one.
bool image_fetch_pending(Realm::Internals&, dom::Element&);
std::optional<std::pair<int, int>> realm_picture_size(Realm::Internals&, dom::Element&);
// An <img>'s load or error event went out: the promises its decode() calls
// made while it was on its way are settled (HtmlElements.cpp).
void settle_image_decodes(Realm::Internals&, js::Value const& image, bool available);
// An ImageData as the structured clone carries it (it is serializable): its
// size and a copy of its bytes; nullopt for an object that is not one. And a
// new ImageData in a realm from one (a RangeError pending on nullopt).
struct ImageDataCopy {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> bytes;
};
std::optional<ImageDataCopy> image_data_copy(js::Object const&);
std::optional<js::Value> image_data_from_copy(Realm::Internals&, ImageDataCopy const&);
// An ImageBitmap as the structured clone carries it (HTML §8.10: it is
// serializable and transferable): its pictures themselves, which are never
// written again once made, so every clone shares them — in another agent
// too. nullopt for an object that is not one. `closed` says its bitmap is
// gone ([[Detached]]), which nothing clones or transfers.
struct ImageBitmapCopy {
    std::shared_ptr<void const> surface;
    std::shared_ptr<void const> straight;
    std::shared_ptr<void const> turned;
    int width = 0;
    int height = 0;
    bool origin_clean = true;
    bool closed = false;
};
std::optional<ImageBitmapCopy> image_bitmap_copy(js::Object const&);
// What a canvas element shares with the OffscreenCanvas it gave its control
// to, which may be another agent's: the last picture that one has shown.
struct CanvasPlaceholder {
    std::mutex mutex;
    std::shared_ptr<Bitmap const> picture; // null before the first, and for one without pixels
    std::pair<int, int> size { 0, 0 }; // that picture's
    bool origin_clean = true;
    std::uint64_t painted = 0;
    std::function<void()> wake; // the element's agent's loop; called outside the lock
};
// An OffscreenCanvas on its way to another realm. nullopt for an object
// that is not one; one with a context, or gone already, cannot be sent.
struct OffscreenCanvasCopy {
    double width = 0;
    double height = 0;
    std::shared_ptr<CanvasPlaceholder> placeholder;
    bool detached = false;
    bool has_context = false;
};
std::optional<OffscreenCanvasCopy> offscreen_canvas_copy(js::Object const&);
js::Value offscreen_canvas_from_copy(Realm::Internals&, OffscreenCanvasCopy const&);
void detach_offscreen_canvas(js::Object&);
// What the OffscreenCanvases of this realm have drawn, given to the
// elements they draw for (HTML's "update the rendering" of an event loop).
void show_offscreen_canvases(Realm::Internals&);
// The canvas elements of this realm that an OffscreenCanvas draws for, each
// given the size of the picture it was last given.
void size_placeholder_canvases(Realm::Internals&);
js::Value image_bitmap_from_copy(Realm::Internals&, ImageBitmapCopy const&);
// An ImageBitmap closed, as a transfer leaves the one it took.
void close_image_bitmap(js::Object&);
// WebGL.cpp: WebGLRenderingContext and WebGL2RenderingContext over the GL
// state of gpu/gl, the objects they make, WebGLContextEvent and the
// extensions.
void install_webgl(Realm::Internals&);
// getContext for "webgl", "experimental-webgl" and "webgl2": the context
// the canvas has when it is of that kind, or a new one; the value null
// when it cannot have one (its context is of another kind, or the machine
// draws no WebGL). `context` is the canvas's, and is set when one is made.
Native webgl_context_for(Realm::Internals&, dom::Element& canvas, js::Object*& context, std::string_view id, js::Value const& options);
bool is_webgl_context_id(std::string_view id);
// What a canvas's WebGL context has drawn, for the canvas's own picture:
// its size (none while the context is lost); whether its pixels have
// changed since they were last brought over; whether the context keeps its
// colors multiplied by alpha; and the bringing over, into a picture of
// that size with the top row first, the colors multiplied or not as asked
// (false when there is nothing to bring: the context is lost).
// webgl_drawn says the page drew since the host was last shown the
// picture, and webgl_shown that the host has been shown it now: the
// drawing buffer is cleared then, unless the context preserves it.
std::pair<int, int> webgl_buffer_size(js::Object& context);
bool webgl_changed(js::Object& context);
bool webgl_premultiplied(js::Object& context);
bool webgl_present(Realm::Internals&, js::Object& context, std::uint8_t* rgba, bool premultiply);
bool webgl_drawn(js::Object& context);
void webgl_shown(Realm::Internals&, js::Object& context);
void webgl_canvas_resized(Realm::Internals&, js::Object& context, int width, int height);
// A CanvasImageSource's pixels as a texture takes them (Canvas.cpp): eight
// bits of red, green, blue and alpha, the top row first, with the colors
// straight where the source has them so (an image, a video's frame) and
// premultiplied where it keeps them so (a canvas, an ImageBitmap).
// Nothing usable (and no error) for a source with no picture yet; the
// exception pending on nullopt.
struct TexturePicture {
    int width = 0;
    int height = 0;
    PixelView pixels; // held by `kept`
    std::shared_ptr<void const> kept;
    bool premultiplied = false;
    // The pixels go in as they are (an ImageBitmap's): the pixel store's
    // flip and its say on alpha do not apply.
    bool as_is = false;
    bool origin_clean = true;
    bool usable = false;
};
Native texture_picture(Realm::Internals&, js::Value const& source, TexturePicture& out, std::string_view method, std::string_view interface);
// A CryptoKey as the structured clone carries it (WebCrypto.cpp; it is
// serializable, and IndexedDB keeps keys this way): its slots and material
// as bytes, nullopt for an object that is not one; and a new CryptoKey in a
// realm from them, nullopt for bytes that are not one.
std::optional<std::vector<std::uint8_t>> crypto_key_copy(js::Object const&);
std::optional<js::Value> crypto_key_from_copy(Realm::Internals&, std::span<std::uint8_t const>);
// A video element's picture now, and whether it shows one (Media.cpp).
std::shared_ptr<Bitmap const> media_current_picture(Realm::Internals&, dom::Element&);
// A 2D matrix as DOMMatrix2DInit gives it, validated and fixed up (a
// TypeError pending on nullopt); and a new DOMMatrix of one (Geometry.cpp).
struct Matrix2D {
    double a = 1;
    double b = 0;
    double c = 0;
    double d = 1;
    double e = 0;
    double f = 0;
};
std::optional<Matrix2D> matrix_2d_from_init(Realm::Internals&, js::Value const& init);
js::Value new_dom_matrix_2d(Realm::Internals&, Matrix2D const&);
// A new DOMPoint (x, y, 0, 1), and the four numbers of a DOMPointInit or a
// point (a TypeError pending on nullopt) (Geometry.cpp).
js::Value new_dom_point(Realm::Internals&, double x, double y);
// A DOMPoint that is a view of something `owner` holds: `read` gives its x
// and y before each read (nullopt once what it viewed is gone: it keeps the
// numbers it has), `write` takes them after each write; with no `write`,
// writing one is a NoModificationAllowedError (Geometry.cpp).
js::Value new_bound_dom_point(Realm::Internals&, js::Object& owner, std::function<std::optional<std::pair<double, double>>()> read,
    std::function<void(double, double)> write);
// A DOMRect that is a view of something `owner` holds: `read` gives its four
// numbers before each read, `write` takes them after each write; with no
// `write`, writing one is a NoModificationAllowedError (Node.cpp).
js::Value make_bound_rect(Realm::Internals&, js::Object& owner, std::function<std::array<double, 4>()> read,
    std::function<void(std::array<double, 4> const&)> write);
std::optional<std::array<double, 4>> dom_point_from_init(Realm::Internals&, js::Value const&);
// Custom elements (CustomElements.cpp, HTML §4.13): the registry, the
// HTMLElement constructor a page's class calls through, and the callbacks
// the tree owes a definition.
void install_mutation_observer(Realm::Internals&); // Mutations.cpp: MutationObserver, MutationRecord
void trace_mutation_observers(Realm::Internals const&, js::Tracer&);
// The observers a realm made stop watching: the realm is ending.
void drop_mutation_observers_of(Realm::Internals&);
// Intersection.cpp: IntersectionObserver and its entries. The update runs
// at the end of each turn of the event loop, and measures only when a
// target was added, the tree or the scroll or the viewport moved, or a
// quarter of a second has passed; true when it queued entries.
void install_intersection_observer(Realm::Internals&);
void trace_intersection_observers(Realm::Internals const&, js::Tracer&);
bool update_intersection_observations(Realm::Internals&, bool force = false);
// ResizeObserver.cpp: the observers, and their update after layout — true when
// a callback was called.
void install_resize_observer(Realm::Internals&);
void trace_resize_observers(Realm::Internals const&, js::Tracer&);
bool update_resize_observations(Realm::Internals&);
// css-sizing-4 §6.3, at the time resize observations are determined: each
// element of the document laid out with contain-intrinsic-size: auto and
// its contents shown remembers its content box; one that has left the
// document forgets. Taken at each rendering update, and on the observers'
// slower clock when the page asks for no frames.
void update_remembered_sizes(Realm::Internals&);
// The last successful position options (css-anchor-position-1 §4.2), taken
// from the layout at the same time.
void update_last_tries(Realm::Internals&);
// Performance.cpp: the timeline on `performance` and PerformanceObserver; the
// document's load finished (its navigation entry reaches the observers).
void install_performance_timeline(Realm::Internals&);
void performance_navigation_done(Realm::Internals&);
void trace_performance(Realm::Internals const&, js::Tracer&);
// Animations.cpp: Web Animations (Animation, KeyframeEffect, the timelines,
// element.animate) over the model in css/Animation.h, and the rendering
// update the agent runs at each frame — the animations updated and their
// events sent, then requestAnimationFrame's callbacks with one timestamp.
void install_animations(Realm::Internals&);
// The realm's document has animations now: they take its clock and frames.
void animations_made(Realm::Internals&);
void trace_animations(Realm::Internals const&, js::Tracer&);
int request_animation_frame(Realm::Internals&, js::Value const& callback);
void cancel_animation_frame(Realm::Internals&, int id);
// When the agent's next rendering update is due (on the hooks' clock), if
// anything wants one; and the update itself, run from the page's realm
// when it is due — true when it ran.
std::optional<double> next_rendering_update(Agent const&);
// The document's SMIL timeline (Animations.cpp): made, with `make`, when
// there is none yet; told that the document has loaded, which starts its
// clocks; and told of every event on its way to an element, for the
// animations that begin or end by events.
svg::SmilTimeline* smil_timeline(Realm::Internals&, bool make);
void smil_document_loaded(Realm::Internals&);
void smil_event_dispatched(Realm::Internals&, EventObject const&, dom::Node const* target);
// What a length written on an SVG element needs to become user units
// (SvgElements.cpp): its font size and the viewport its percentages are of.
struct SmilLengthContext {
    double font_size = 16;
    double viewport_width = 0;
    double viewport_height = 0;
};
SmilLengthContext smil_length_context_of(Realm::Internals&, dom::Element const&);
bool run_rendering_update(Realm::Internals& page, double now);
// What the tree tells the observers: children added or taken away, an
// attribute written, a text node changed.
void mutation_children_changed(Realm::Internals&, dom::Node& parent, std::vector<dom::Node*> const& added,
    std::vector<dom::Node*> const& removed, dom::Node* previous, dom::Node* next);
void mutation_attribute_changed(Realm::Internals&, dom::Element&, std::string_view namespace_uri, std::string_view local_name,
    std::optional<std::string> const& old_value);
void mutation_character_data_changed(Realm::Internals&, dom::Node&, std::optional<std::string> const& old_value);
void slot_change_signalled(Realm::Internals&);
void install_custom_elements(Realm::Internals&);
// ShadowDom.cpp: attachShadow, ShadowRoot, the slot element's assigned
// nodes, assignedSlot, getRootNode.
void install_shadow_dom(Realm::Internals&);
void trace_custom_elements(Realm::Internals const&, js::Tracer&);
// The definition for a local name, or null where there is none.
CustomElementDefinition* custom_element_definition(Realm::Internals&, std::string_view local_name);
// Runs a definition's constructor over an element that has none yet, and
// then the callbacks its arrival owes.
// `from_parser`: the element is one the parser is making now, and its
// constructor runs as it would for a new element — before the attributes
// the tag wrote are on it (HTML §13.2.6.1); they are put back afterwards
// and told to the class as changes.
void upgrade_custom_element(Realm::Internals&, dom::Element&, bool from_parser = false);
// Makes an element of a defined name by running its class, which is how
// createElement answers for one: null with the exception pending when the
// constructor threw.
Native construct_custom_element(Realm::Internals&, std::string_view local_name);
// A subtree that entered or left a document: the connected and
// disconnected callbacks of every custom element in it, and an upgrade for
// any element whose definition arrived while it was out of the tree.
// A name a page may give an element of its own (HTML §4.13.1), and
// whether the class defined for an element turned attachShadow off
// (its static disabledFeatures).
bool is_valid_custom_element_name(std::string_view name);
bool custom_element_disables_shadow(Realm::Internals&, dom::Element const& element);
void custom_elements_inserted(Realm::Internals&, dom::Node& subtree);
// An element the parser has just inserted, whose name a class may have been
// defined for: it is made that class's element now, and told it is connected.
void custom_element_parsed(Realm::Internals&, dom::Element& element);
void custom_elements_removed(Realm::Internals&, dom::Node& subtree);
// A subtree that cloneNode or importNode just made: every element of a
// defined name in it is upgraded as the call returns, whether or not it is
// in a document yet (DOM "clone a node" creates it with the synchronous
// custom elements flag unset, which enqueues the upgrade), so a template
// stamped and configured before it is inserted is configured on the class.
void custom_elements_cloned(Realm::Internals&, dom::Node& subtree);
// An attribute a definition asked to watch was set, changed or removed.
void custom_element_attribute_changed(Realm::Internals&, dom::Element&, std::string_view name,
    std::optional<std::string> const& old_value);
// ElementInternals (ElementInternals.cpp, HTML §4.13.7): attachInternals on
// HTMLElement's prototype, the interfaces (a group of their own), and the
// form-associated custom elements' part in their forms.
void install_attach_internals(Realm::Internals&, js::Object& html_element_prototype);
void install_element_internals(Realm::Internals&);
// An element of a form-associated class became one of its own: it joins the
// forms, and is told its form and whether it is disabled.
void form_associated_became(Realm::Internals&, dom::Element&);
// The tree or an attribute changed: each form-associated element whose
// form or disabled state moved is told so.
void form_associated_check(Realm::Internals&);
// The same after these subtrees entered or left a tree, when anything in
// them can change a form owner or a disabled state.
void form_associated_tree_changed(Realm::Internals&, std::span<dom::Node* const> subtrees);
// Its form was reset (formResetCallback).
void form_associated_reset(Realm::Internals&, dom::Element&);
// What it adds to its form's data set: its submission value under its
// name, or its own entries; nothing when it set none.
void internals_form_entries(Realm::Internals&, dom::Element const&, std::vector<FormEntry>& out);
// A form-associated element's form owner (§4.10.17.3): connected with a form
// attribute, the form that names in its tree; otherwise its nearest form
// ancestor; null for none.
dom::Element* form_owner_of(Realm::Internals&, dom::Element&);
// Activation (HTML §6.4, DOM §2.9): a click dispatched with what it sets off
// — a checkbox or radio button checked before and put back if the click is
// canceled, a form submitted or reset, a hyperlink followed, a label's
// control clicked, a summary's details toggled — on the click's target or
// its nearest ancestor that has such a behaviour. `dispatch` sends the
// click and answers whether it went uncanceled (HtmlElements.cpp).
bool dispatch_with_activation(Realm::Internals&, dom::Element& target, bool bubbles, std::function<bool()> const& dispatch);
// A hyperlink followed to `url` in the navigable its target names, or a
// new one (Window.cpp).
// What a link or a form says of the window it goes to: its target, its rel
// and its referrerpolicy.
struct LinkManner {
    std::string target;
    bool noreferrer = false;
    bool noopener = false;
    bool opener = false;
    std::string referrer_policy;
};
LinkManner link_manner(dom::Element const&, std::string target);
void follow_hyperlink(Realm::Internals&, net::Url const& url, LinkManner const&);
// The navigable a target names from here, null for a new window; and that
// window opened, by the rules a popup is held to (Window.cpp).
Realm::Internals* choose_navigable(Realm::Internals&, std::string const& target);
void open_window_for(Realm::Internals&, net::Url const& url, LinkManner const&, std::shared_ptr<net::PostedForm const> const& post);
// What a link's or a form's target is, the submitter's formtarget before it
// and the document's base after it (FormSubmission.cpp).
std::string target_of(dom::Element const& element, dom::Element const* submitter = nullptr);
// A form submitted (HTML §4.10.21.3): checked and announced first, unless it
// was submit() that asked.
void submit_form(Realm::Internals&, dom::Element& form, dom::Element* submitter, bool by_submit_method);
// The form's entries added to a FormData, and its formdata event; false when
// they are being gathered already.
// Text with each lone surrogate a script left in it made U+FFFD (a USVString).
std::string scalar_values(std::string const& text);
bool construct_entry_list(Realm::Internals&, dom::Element& form, dom::Element* submitter, js::Object& data,
    html::Encoding encoding = html::Encoding::Utf8);
// The script's half of a submission: the constraints and the submit event.
bool request_submission(Realm::Internals&, dom::Element& form, dom::Element* submitter);
std::vector<dom::Node*> form_controls(Realm::Internals&, dom::Element& form);
BlobObject* file_object_for(Realm::Internals&, dom::forms::ChosenFile const& file);
// The realm of the frame tree whose document this is; null for none.
Realm::Internals* realm_of_document(Realm::Internals&, dom::Document const&);
// A dialog closed, with what it returns when that is given.
void close_dialog(Realm::Internals&, dom::Element& dialog, std::optional<std::string> const& result, dom::Element const* source = nullptr);
// The constraint validation pieces the controls have (HtmlElements.cpp):
// willValidate, checkValidity's steps for one element, its labels, and a
// new ValidityState reading its flags.
bool will_validate_element(dom::Element const&);
bool check_validity_of(Realm::Internals&, dom::Element&);
// The same, and an element that isn't valid is given the focus and the
// reader told why.
bool report_validity_of(Realm::Internals&, dom::Element&);
js::Value labels_of(Realm::Internals&, dom::Element&);
// What a form's named property `name` is (HTML §4.10.3): the one control of
// that id or name, a RadioNodeList of several, else such an img; undefined
// for none.
js::Value form_named_item(Realm::Internals&, dom::Element& form, std::string_view name);
// form[0]: its elements by number, and how many there are.
std::vector<dom::Node*> const& form_members(Realm::Internals&, dom::Element& form);
// The names it answers to: its elements' ids and names, its images', and
// the ones an element of it was reached by before.
std::vector<std::string> form_names(Realm::Internals&, dom::Element& form);
js::Object* new_validity_state(Realm::Internals&, NodeWrapper&);
// A DataTransfer holding the formats given (Events.cpp), and the formats a
// DataTransfer holds (none for any other object).
js::Object* new_data_transfer(Realm::Internals&, std::vector<std::pair<std::string, std::string>> data, bool read_only);
// The files a DataTransfer carries (a drag from another program).
void set_data_transfer_files(Realm::Internals&, js::Object&, std::vector<dom::forms::ChosenFile> files);
void set_data_transfer_data(Realm::Internals&, js::Object&, std::vector<std::pair<std::string, std::string>> data);
std::vector<std::pair<std::string, std::string>> data_transfer_data(js::Object const&);
// A drag's store (DragDrop.cpp): the mode an event of the drag gives it, and
// its effects (effectAllowed when `allowed`, else dropEffect).
void set_drag_store_mode(js::Object&, bool read_only, bool protected_mode);
std::string data_transfer_effect(js::Object const&, bool allowed);
void set_data_transfer_effect(js::Object&, bool allowed, std::string value);
// A media element's src attribute was set, changed or removed: it loads again.
void media_src_changed(Realm::Internals&, dom::Element&);
// A media element or a <source> put into a tree, by the parser or a script:
// what it came with is loaded. And a media element taken out of one: paused.
bool is_media_tag(dom::Element const&);
void media_inserted(Realm::Internals&, dom::Element&);
void media_removed(Realm::Internals&, dom::Element&);
// Its preload or autoplay attribute changed: a file put off may be wanted.
void media_preload_changed(Realm::Internals&, dom::Element&);
// What media elements have still to choose is chosen: the document is about to
// say it has loaded.
void settle_media_choices(Realm::Internals&);
// The video elements' pictures now (Realm::video_frames), and the states
// behind them kept for the garbage collector.
std::vector<VideoFrame> media_video_frames(Realm::Internals&);
std::size_t media_settle_video(Realm::Internals&, double timeout_ms);
std::optional<MediaStatus> media_status(Realm::Internals&, dom::Element const&);
void media_action(Realm::Internals&, dom::Element const&, MediaAction, double value);
void trace_presenting_media(Realm::Internals const&, js::Tracer&);
// The Fullscreen API (Fullscreen.cpp): requestFullscreen(), exitFullscreen()
// and the host's own exit (Esc), document.fullscreenElement and
// fullscreenEnabled, and full screen ended when its element leaves the
// document (checked once a turn).
Native request_fullscreen(Realm::Internals&, dom::Element&);
Native exit_fullscreen_promise(Realm::Internals&);
void exit_fullscreen(Realm::Internals&, std::optional<js::PromiseCapability> const&);
js::Value fullscreen_element(Realm::Internals&);
bool fullscreen_enabled(Realm::Internals const&);
void check_fullscreen_element(Realm::Internals&);
void trace_fullscreen(Realm::Internals const&, js::Tracer&);
// Names a MediaSource by this blob: URL; false for any other value.
bool register_media_source_url(Realm::Internals&, js::Value const&, std::string const& url);
// Arms a timer of the realm's that calls a native function (Tasks.cpp).
void schedule_native(Realm::Internals&, double delay_ms, js::Value const& function);
// A worker's realm, after the installers above: the window taken out of the
// global object — every name they gave it that a worker's scope does not
// have — and the DedicatedWorkerGlobalScope put in its place.
void install_worker_scope(Realm::Internals&, std::vector<js::PropertyKey> const& language_globals);

// The loop's part in the workers of an agent's documents (Workers.cpp). A
// turn: a worker that runs on this thread runs what is due, and whatever
// each worker has for its document — messages, errors, console lines — is
// delivered. When the next turn is due, on the hooks' clock, and whether
// any is: what the workers' own timers and undelivered words ask for.
// pump_workers answers whether anything ran.
bool pump_workers(Agent&);
std::optional<double> workers_next_due(Agent const&, double now);
bool workers_pending(Agent const&);
// A document unloading: its workers are told to end, and end at the next turn.
void terminate_workers(Realm::Internals&);
// Ends every WebSocket the realm's document opened, telling nobody: it unloads.
void abort_websockets(Realm::Internals&);
void install_websockets(Realm::Internals&); // WebSockets.cpp: WebSocket
// BroadcastChannel.cpp: BroadcastChannel, and the open channels a collection keeps.
// ExtensionPosts.cpp: what an extension's pages and its service worker write to each other by.
void add_extension_posts(js::Interpreter&, js::Object& bridge);
void install_clipboard(Realm::Internals&); // Clipboard.cpp: Clipboard, ClipboardItem
void install_web_locks(Realm::Internals&); // WebLocks.cpp: LockManager, Lock
void trace_web_locks(Realm::Internals const&, js::Tracer&);
void release_web_locks(Realm::Internals&); // the realm's document is going away
void install_web_apis(Realm::Internals&); // WebApis.cpp: Scheduler and its kin, XPath
void install_own_page(Realm::Internals&); // Extension.cpp: sashfoldPage, on a page of the browser's own that changes in place
void install_extension_api(Realm::Internals&); // Extension.cpp: chrome and browser, on an extension's own page
void install_broadcast_channel(Realm::Internals&);
void install_storage(Realm::Internals&); // Storage.cpp
// Gives localStorage and sessionStorage the areas of the document's origin,
// again once that origin is known for a document that takes its creator's.
void attach_storage(Realm::Internals&);
// What a document keeps in a page of another site is kept apart from what it
// keeps in its own pages, and in every other site's: "^" and the site of the
// page, which its place in every store is named by after its origin. Nothing
// in a page of its own site, and for an extension's, whose page or frame it is.
std::string storage_within(Realm::Internals&);
// Notifications.cpp: Notification, with the permission denied.
void install_notifications(Realm::Internals&);
void trace_notifications(Realm::Internals&, js::Tracer&);
// MediaStream.cpp: MediaStream, MediaStreamTrack and what goes with them;
// navigator.mediaDevices, in a secure context; navigator.permissions; what a
// collection keeps of them; the page seen again; and a document unloading,
// which lets go of every device.
void install_media_streams(Realm::Internals&);
void install_media_devices(Realm::Internals&, js::Object& navigator);
void install_permissions(Realm::Internals&, js::Object& navigator);
void trace_media_streams(Realm::Internals&, js::Tracer&);
void media_streams_seen(Realm::Internals&);
void end_media_streams(Realm::Internals&);
// PermissionsPolicy.cpp: whether the document may use a feature, and
// document.permissionsPolicy.
bool feature_enabled(Realm::Internals&, std::string_view feature);
void install_permissions_policy(Realm::Internals&);
// A page's own document, from any of its frames' (Auxiliary.cpp); and a
// document with all of the frames under it, itself first (Notifications.cpp).
Realm::Internals& top_of(Realm::Internals&);
void each_realm_under(Realm::Internals&, std::vector<Realm::Internals*>& out);
// WebAuthn.cpp: navigator.credentials (Credential Management) with the
// public-key credential type of Web Authentication, put on the navigator
// of a secure context; the waiting calls a collection keeps; and a document
// unloading, whose ceremonies are cancelled and whose calls are forgotten.
void install_web_authn(Realm::Internals&, js::Object& navigator);
void trace_web_authn(Realm::Internals&, js::Tracer&);
void end_credential_calls(Realm::Internals&);
// What the reader has said of this document's notifications: the host's
// word for a page's own document in a secure context, "denied" for the rest.
std::string notification_permission(Realm::Internals&);
void trace_broadcast_channels(Realm::Internals const&, js::Tracer&);
// FontFace.cpp: FontFace; the set members of document.fonts (FontFaceSet);
// the faces in it, which a collection keeps.
void install_font_face(Realm::Internals&);
void install_font_face_set_members(Realm::Internals&, js::Object& font_face_set);
void trace_font_faces(Realm::Internals const&, js::Tracer&);
// An exception nothing in a worker's scope dealt with, on its way to the
// document that started the worker: called in the worker's realm.
void worker_report_error(Realm::Internals&, std::string const& message, std::string_view where);
// Whether a worker's realm has been closed (self.close(), or its end).
bool worker_closing(Realm::Internals const&);

// Messages (Tasks.cpp). Fires a MessageEvent carrying `data` at `target` — a
// port, a window, a Worker, a worker's scope — with the ports the message
// transferred, from the origin given; and the messageerror event in its
// place for a message that could not be made in the receiving realm.
void deliver_message(Realm::Internals&, js::Object* target, js::Value const& data, std::string_view origin, js::Value const& source,
    std::span<js::Value const> transferred, std::optional<Origin> const& sender_origin = std::nullopt, std::string_view type = "message");
void deliver_message_error(Realm::Internals&, js::Object* target, std::string_view origin, js::Value const& source,
    std::optional<Origin> const& sender_origin = std::nullopt);

// Origins (Origin.cpp): a URL's origin, a new opaque one each time for a URL
// without a tuple; and the origin of a realm's document, its opaque origin
// one identity for as long as the realm lasts.
Origin origin_of_url(net::Url const&);
Origin document_origin(Realm::Internals&);
std::uint64_t new_opaque_identity();

// User activation (Activation.cpp): whether the reader acted on this window a
// moment ago, and whether they ever have; that they are acting on it now; and
// that what they did has been used up, for every window of the page.
bool has_transient_activation(Realm::Internals&);
bool has_sticky_activation(Realm::Internals&);
// Whether the document is using a camera or a microphone now.
bool is_capturing(Realm::Internals const&);
void notify_activation(Realm::Internals&);
void consume_activation(Realm::Internals&);
void install_user_activation(Realm::Internals&, js::Object& navigator);
// Whether the window is in a page of another origin.
bool inside_another_origin(Realm::Internals&);
bool same_origin(Origin const&, Origin const&);
// The value of an SVG element's href attribute in no namespace, else of its
// href in the XLink namespace (SVG 2 §16.1.1); null for neither (Node.cpp).
std::string const* svg_href(dom::Element const&);
// Writes it: to the attribute svg_href reads, in that attribute's namespace,
// and to an href in no namespace when the element has neither (Node.cpp).
void set_svg_href(Realm::Internals&, dom::Element&, std::string value);

// Objects the style file makes for the node bindings.
js::Value make_token_list(Realm::Internals&, dom::Element&, std::string attribute); // classList, relList
js::Value make_style_declaration(Realm::Internals&, dom::Element*, bool computed); // element.style, getComputedStyle
// The same over a rule's declarations, its parentRule `owner_rule`.
js::Value make_rule_style_declaration(Realm::Internals&, std::shared_ptr<DeclarationStore>, js::Object* owner_rule, bool position_try = false);
// What the CSS object model writes and reads a declaration block and a
// run of component values as (Style.cpp).
std::string css_declarations_text(std::vector<css::Declaration> const&);
std::string css_values_text(std::vector<css::ComponentValue> const&);
// commitStyles(): a property's computed value as getComputedStyle writes it,
// and one declaration set in an element's style attribute (Style.cpp).
std::string computed_value_text(Realm::Internals&, dom::Element&, css::ComputedStyle const&, std::string const& name);
void write_inline_declaration(Realm::Internals&, dom::Element&, std::string const& name, std::string const& value);
// The CSSStyleSheet of a <style> or stylesheet <link> element, made the
// first time it is asked for and the same object after; null for an
// element that carries none (Cssom.cpp).
js::Value style_sheet_of(Realm::Internals&, dom::Element&);
// The `disabled` of a style element, HTML's or SVG's (HTML §4.2.6): its
// style sheet's disabled flag, false and unwritable while it has no sheet.
void install_style_sheet_disabled(Realm::Internals&, js::Object& prototype);
// document.styleSheets: the document's sheets in tree order.
js::Value style_sheet_list(Realm::Internals&, dom::Document&);
js::Value make_dataset(Realm::Internals&, dom::Element&);
// The element's wrapper as the node wrapper it is.
NodeWrapper& wrapper_for(Realm::Internals&, dom::Node&);

// Control state through the hooks, else the realm's fallback.
std::string control_value_of(Realm::Internals&, dom::Element const&);
void set_control_value_of(Realm::Internals&, dom::Element const&, std::string value);
void clamp_text_selection(Realm::Internals&, dom::Element const&, bool newly_selectable = false);
std::pair<std::vector<dom::forms::ChosenFile>, std::uint64_t> chosen_files_of(Realm::Internals&, dom::Element const&);
void set_chosen_files_of(Realm::Internals&, dom::Element const&, std::vector<dom::forms::ChosenFile>);
class BlobObject;
BlobObject* file_object_for(Realm::Internals&, dom::forms::ChosenFile const&);
// A file input's FileList, the same one until the choice changes.
js::ArrayObject* file_list_of(Realm::Internals&, dom::Element&);
void clamp_text_selection_to(Realm::Internals&, dom::Element const&, std::size_t length);
bool control_checked_of(Realm::Internals&, dom::Element const&);
void set_control_checked_of(Realm::Internals&, dom::Element const&, bool checked);
// What the reader or a script said of a control's checkedness, an option's
// selectedness, or a select left empty; nothing while the markup's stands.
std::optional<bool> dirty_checked_of(Realm::Internals&, dom::Element const&);
std::vector<dom::Element const*> selected_options_of(Realm::Internals&, dom::Element const& select);
void control_attribute_changed(Realm::Internals&, dom::Element&, std::string_view name, std::optional<std::string> const& old_value);
void copy_control_state(Realm::Internals&, dom::Element const& source, dom::Element& clone);
// Focus moves: the hook, the events, the fallback (HtmlElements.cpp).
// move_focus without options is the focusing steps alone (autofocus, blur,
// the fixup): nothing scrolled. With them it is element.focus()'s.
struct FocusOptions {
    bool prevent_scroll = false;
    std::optional<bool> focus_visible;
};
void move_focus(Realm::Internals&, dom::Element const* element);
void move_focus(Realm::Internals&, dom::Element const* element, FocusOptions const&);
void fire_focus_events(Realm::Internals&, dom::Element const* previous, dom::Element const* element);
void fire_blur_events(Realm::Internals&, dom::Element const& previous, dom::Element const* next);
void fire_focus_in_events(Realm::Internals&, dom::Element const& element, dom::Element const* previous);
// Whether an element is a focusable area as dom::focus decides it, with the
// frame tree's styles.
bool is_focusable(Realm::Internals&, dom::Element const&);
// document.activeElement (HTML §6.6.6): the focused element retargeted to
// this document — a frame's container when the focus is in the frame, a
// shadow host when it is in its tree; null when the focus is elsewhere.
dom::Element const* active_element(Realm::Internals&);
// document.hasFocus(): the focus is in this document or a frame below it.
bool document_has_focus(Realm::Internals&);
// The focus fixup rule, at the rendering update: true when it moved the focus.
bool focus_fixup(Realm::Internals&);
// Tab where the host has no window of its own (Realm::sequential_focus).
void sequential_focus(Realm::Internals&, bool backward);
// Scrolling.cpp. A scroller is its element, or null for the page.
// A scroll a script asks for, in CSS px, a side not given staying where it
// is: held within reach, brought to rest on a snap point, and made at once
// or gliding, as `behavior` or the scroller's scroll-behavior says.
void scroll_to_place(Realm::Internals&, dom::Element const* scroller, std::optional<double> x, std::optional<double> y,
    ScrollMoves::Behavior, layout::SnapIntent);
// The `behavior` of a ScrollOptions; nullopt having thrown.
std::optional<ScrollMoves::Behavior> scroll_behavior_argument(Realm::Internals&, js::Value const& options);
// scrollIntoView (CSSOM View §6.5): each box that scrolls around the element,
// innermost first, and then the page, brought to show it, its scroll-margin
// with it, in the part scroll-padding leaves; the innermost alone with
// `nearest_container`.
void scroll_into_view(Realm::Internals&, dom::Element&, std::string const& block, std::string const& inline_side,
    ScrollMoves::Behavior, bool nearest_container);
void scroll_into_view_nearest(Realm::Internals&, dom::Element&);
// scroll at what moved and scrollend where a scroll is over, in one task.
void queue_scroll_events(Realm::Internals&);
// The rendering update's part: the glides moved on, and the reader's
// scrolls brought to rest; whether a frame is wanted for either.
void advance_scrolls(Realm::Internals&, double now);
bool scrolls_want_frame(Realm::Internals const&);
void wish_for_scroll_frames(Realm::Internals&); // Animations.cpp
// The scrollers that snap put back on their snap points when a layout moved
// them (css-scroll-snap-1 §6.3); whether any was.
bool snap_after_layout(Realm::Internals&);
// TypedOm.cpp: CSSUnitValue, CSS.px() and the rest.
void install_typed_om(Realm::Internals&);
js::Value make_unit_value(Realm::Internals&, double value, std::string unit);
std::optional<std::pair<double, std::string>> unit_value_of(js::Value const& value);
// Any CSSNumericValue as CSS text (a CSSMathValue as its math function);
// nullopt for anything else.
std::optional<std::string> numeric_value_text(js::Value const& value);
// A CSSColorValue as CSS text; nullopt for anything else.
std::optional<std::string> color_value_text(js::Value const& value);
std::optional<LayoutBox> client_box(Realm::Internals&, dom::Element const&); // Node.cpp
// Autofocus (HTML §6.6.7): an inserted tree with [autofocus] in it is a
// candidate; the candidates are flushed at the end of a turn.
void note_autofocus_candidates(Realm::Internals&, dom::Node const& inserted);
bool flush_autofocus_candidates(Realm::Internals&);
dom::Element const* focused_element(Realm::Internals&);
// What the focus rules (dom::focus) ask of the frame tree this realm is in.
dom::focus::Environment focus_environment(Realm::Internals&);

// Helpers shared by the installers.

// Makes an interface: a constructor on the global (throwing "Illegal
// constructor" when called unless `construct` is given) whose prototype
// inherits `parent`'s; registered under `name`. A constructor given as a
// plain function (a lambda that captures nothing) costs the realm no
// closure; one that captures is made of closures as before.
js::Object* define_interface(Realm::Internals&, std::string_view name, js::Object* parent_prototype);
js::Object* define_interface(Realm::Internals&, std::string_view name, js::Object* parent_prototype,
    js::NativeFunction::ConstructCallback construct, int length = 0);
// The same around a prototype already made, for an interface whose
// prototype is an exotic object.
js::Object* define_interface_with(Realm::Internals&, std::string_view name, js::Object& prototype);
js::Object* define_interface_with(Realm::Internals&, std::string_view name, js::Object& prototype,
    js::NativeFunction::ConstructCallback construct, int length = 0);
js::Object* define_plain_interface(Realm::Internals&, std::string_view name, js::Object& prototype,
    js::NativeFunction::ConstructEntry construct, int length);
template<typename F>
concept PlainConstruct = std::convertible_to<F, js::NativeFunction::ConstructEntry> && !std::same_as<std::remove_cvref_t<F>, std::nullptr_t>;
template<PlainConstruct C>
js::Object* define_interface_with(Realm::Internals& in, std::string_view name, js::Object& prototype, C&& construct, int length = 0)
{
    return define_plain_interface(in, name, prototype, static_cast<js::NativeFunction::ConstructEntry>(construct), length);
}
js::Object* new_interface_prototype(Realm::Internals&, js::Object* parent_prototype);
template<PlainConstruct C>
js::Object* define_interface(Realm::Internals& in, std::string_view name, js::Object* parent_prototype, C&& construct, int length = 0)
{
    return define_plain_interface(in, name, *new_interface_prototype(in, parent_prototype), static_cast<js::NativeFunction::ConstructEntry>(construct),
        length);
}
// An accessor pair on a prototype: an IDL attribute, enumerable and
// configurable as WebIDL §3.7.6 has it, so that `for (k in element)`
// lists it the way it does in a browser.
// How a member on an interface's prototype answers a receiver that does not
// implement the interface (WebIDL §3.7.6, §3.7.7): a TypeError "Illegal
// invocation"; a promise rejected with that error, for a member whose type
// is a Promise (every exception of such a member is a rejection, the count
// of its arguments included); or nothing at all — undefined read, a write
// ignored — for an attribute marked [LegacyLenientThis].
enum class MemberKind : std::uint8_t { Plain, ReturnsPromise, LenientThis };
void define_getter(Realm::Internals&, js::Object& prototype, std::string_view name, js::NativeFunction::Callback getter,
    js::NativeFunction::Callback setter = {}, MemberKind kind = MemberKind::Plain);
// The same pair from an interpreter alone.
void define_attribute(js::Interpreter&, js::Object& target, std::string_view name, js::NativeFunction::Callback getter,
    js::NativeFunction::Callback setter = {}, MemberKind kind = MemberKind::Plain);
// A read-only attribute of Promise type.
void define_promise_getter(Realm::Internals&, js::Object& prototype, std::string_view name, js::NativeFunction::Callback getter);
// An IDL operation: a native method that is writable, enumerable and
// configurable (WebIDL §3.7.7), unlike the language's own built-ins, and
// that throws a TypeError when it is called with fewer arguments than
// `length`, which is how many it requires. (`count_arguments` false for a
// caller that counts them itself, after it has looked at `this`.) Given as
// a closure, the member keeps it in its realm's table until it is used.
js::DefinedMethod define_operation(js::Interpreter&, js::Object& target, std::string_view name, int length,
    js::NativeFunction::Callback, bool count_arguments = true, MemberKind kind = MemberKind::Plain);
// An operation of Promise type.
js::DefinedMethod define_promise_operation(js::Interpreter&, js::Object& target, std::string_view name, int length,
    js::NativeFunction::Callback, bool count_arguments = true);

// The same members given as plain functions — which a lambda that captures
// nothing is, and nearly every member is one. Such a member is defined as
// a description (js::NativeSpec): its property is there at once and its
// function object is made when a script first asks for it, since a realm
// has thousands of members and a page calls few. What the closures above
// each held — the receiver check, the argument count, how a refusal is
// said — the description carries as flags, and one guard applies them.
namespace member_flag {
inline constexpr std::uint16_t counts_arguments = js::NativeSpec::HostFlag; // fewer than `length` arguments is refused
inline constexpr std::uint16_t returns_promise = js::NativeSpec::HostFlag << 1; // MemberKind::ReturnsPromise
inline constexpr std::uint16_t lenient_this = js::NativeSpec::HostFlag << 2; // MemberKind::LenientThis
// A window's own member (WindowProxy.cpp): the window's checks stand in
// front of it — whether another origin may reach it, [LegacyLenientThis],
// and the location setter's forwarding to href.
inline constexpr std::uint16_t window = js::NativeSpec::HostFlag << 3;
inline constexpr std::uint16_t window_shown = js::NativeSpec::HostFlag << 4;
inline constexpr std::uint16_t window_lenient = js::NativeSpec::HostFlag << 5;
inline constexpr std::uint16_t window_forwards_href = js::NativeSpec::HostFlag << 6;
}
// The guard of every described member: the receiver must implement the
// interface whose prototype the member was defined on (worked out at the
// function's first call: a member put on the global object or on an
// instance is not checked), then the arguments are counted, then the
// member's own function runs with the receiver found.
Native member_guard(js::Interpreter&, js::NativeFunction&, js::Value const& this_value, Args);
// The name a described member was defined as ("appendChild", "nodeType").
std::string member_name(js::NativeFunction const&);
// `datum` is the definer's own number, read back by the function through
// Interpreter::active_native (which of several properties one function serves).
void define_plain_attribute(js::Interpreter&, js::Object& target, std::string_view name, js::NativeFunction::Entry getter,
    js::NativeFunction::Entry setter, MemberKind kind, std::uint32_t datum = 0);
js::DefinedMethod define_plain_operation(js::Interpreter&, js::Object& target, std::string_view name, int length, js::NativeFunction::Entry,
    bool count_arguments, MemberKind kind, std::uint32_t datum = 0);

template<js::PlainNative G>
void define_attribute(js::Interpreter& interpreter, js::Object& target, std::string_view name, G&& getter)
{
    define_plain_attribute(interpreter, target, name, static_cast<js::NativeFunction::Entry>(getter), nullptr, MemberKind::Plain);
}
template<js::PlainNative G, js::PlainNative S>
void define_attribute(js::Interpreter& interpreter, js::Object& target, std::string_view name, G&& getter, S&& setter,
    MemberKind kind = MemberKind::Plain)
{
    define_plain_attribute(interpreter, target, name, static_cast<js::NativeFunction::Entry>(getter),
        static_cast<js::NativeFunction::Entry>(setter), kind);
}
// A plain getter beside a setter given as a closure, or as none (`{}`).
template<js::PlainNative G>
void define_attribute(js::Interpreter& interpreter, js::Object& target, std::string_view name, G&& getter, js::NativeFunction::Callback setter,
    MemberKind kind = MemberKind::Plain)
{
    if (setter)
        define_attribute(interpreter, target, name, js::NativeFunction::Callback(std::forward<G>(getter)), std::move(setter), kind);
    else
        define_plain_attribute(interpreter, target, name, static_cast<js::NativeFunction::Entry>(getter), nullptr, kind);
}
template<js::PlainNative G>
void define_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, G&& getter)
{
    define_plain_attribute(in.interpreter, prototype, name, static_cast<js::NativeFunction::Entry>(getter), nullptr, MemberKind::Plain);
}
template<js::PlainNative G, js::PlainNative S>
void define_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, G&& getter, S&& setter, MemberKind kind = MemberKind::Plain)
{
    define_plain_attribute(in.interpreter, prototype, name, static_cast<js::NativeFunction::Entry>(getter),
        static_cast<js::NativeFunction::Entry>(setter), kind);
}
template<js::PlainNative G>
void define_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, G&& getter, js::NativeFunction::Callback setter,
    MemberKind kind = MemberKind::Plain)
{
    if (setter)
        define_attribute(in.interpreter, prototype, name, js::NativeFunction::Callback(std::forward<G>(getter)), std::move(setter), kind);
    else
        define_plain_attribute(in.interpreter, prototype, name, static_cast<js::NativeFunction::Entry>(getter), nullptr, kind);
}
template<js::PlainNative G>
void define_promise_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, G&& getter)
{
    define_plain_attribute(in.interpreter, prototype, name, static_cast<js::NativeFunction::Entry>(getter), nullptr, MemberKind::ReturnsPromise);
}
template<js::PlainNative F>
js::DefinedMethod define_operation(js::Interpreter& interpreter, js::Object& target, std::string_view name, int length, F&& callback,
    bool count_arguments = true, MemberKind kind = MemberKind::Plain)
{
    return define_plain_operation(interpreter, target, name, length, static_cast<js::NativeFunction::Entry>(callback), count_arguments, kind);
}
template<js::PlainNative F>
js::DefinedMethod define_promise_operation(js::Interpreter& interpreter, js::Object& target, std::string_view name, int length, F&& callback,
    bool count_arguments = true)
{
    return define_plain_operation(interpreter, target, name, length, static_cast<js::NativeFunction::Entry>(callback), count_arguments,
        MemberKind::ReturnsPromise);
}
// Whether a function object carries no state: a lambda that captures
// nothing, which the accessor templates can call from a plain function by
// making one where they need it.
template<typename F>
concept Stateless = std::is_empty_v<F> && std::is_default_constructible_v<F>;

// That TypeError: "Failed to execute 'name' on 'Interface': 2 arguments
// required, but only 1 present."
Native too_few_arguments(js::Interpreter&, std::string_view operation, std::string_view on, std::size_t required, std::size_t given);
// What an interface's prototype says it is — its @@toStringTag — for the
// messages that name it; nothing for an object that does not say.
std::string interface_name_of(js::Interpreter&, js::Object const& prototype);
// The IDL attributes reflected from content attributes (HTML §2.6.1), in
// Reflect.cpp. Each of these defines one accessor pair on a prototype:
// `property` is the IDL attribute's name, `attribute` the content
// attribute's.

// A string, got and set in a transparent, case-preserving manner.
// `null_to_empty` is WebIDL's [LegacyNullToEmptyString].
void reflect_string(Realm::Internals&, js::Object& prototype, std::string_view property, std::string_view attribute,
    bool null_to_empty = false);
// A boolean attribute reflected (presence / toggle).
void reflect_boolean(Realm::Internals&, js::Object& prototype, std::string_view property, std::string_view attribute);
// A URL-valued attribute: read resolved against the document, written as
// given. `document_url_if_empty` is a form's action, which reads as the
// document's own URL when the attribute is absent or empty.
void reflect_url(Realm::Internals&, js::Object& prototype, std::string_view property, std::string_view attribute,
    bool document_url_if_empty = false);

// One keyword of an enumerated attribute, and the canonical keyword of the
// state it maps to; `canonical` empty means the keyword is its own.
struct ReflectedKeyword {
    std::string_view keyword;
    std::string_view canonical;
};
// An enumerated attribute limited to known values. `missing` names the state
// the attribute is in when it is absent and `invalid` the state it is in when
// its value is no keyword; std::nullopt is a state with no keyword, which the
// IDL attribute reports as "" — or, when `nullable`, as null, which is also
// what setting null writes (it removes the content attribute).
struct ReflectedEnum {
    std::vector<ReflectedKeyword> keywords;
    std::optional<std::string_view> missing;
    std::optional<std::string_view> invalid;
    bool nullable = false;
};
void reflect_enum(Realm::Internals&, js::Object& prototype, std::string_view property, std::string_view attribute,
    ReflectedEnum);

// The numeric reflections. Each parses the content attribute by HTML's rules
// for its kind and answers `fallback` when that fails or the attribute is
// absent; each writes the shortest string for the value it was set to.
enum class ReflectedNumber {
    Long, // a signed integer
    LimitedLong, // ... limited to non-negative numbers: a negative set throws IndexSizeError
    UnsignedLong, // an unsigned integer; a set outside 0..2147483647 writes the fallback
    LimitedUnsignedLong, // ... greater than zero: a set of zero throws IndexSizeError
    FallbackUnsignedLong, // ... greater than zero with fallback: a set of zero writes the fallback
    ClampedUnsignedLong, // ... clamped on getting to [minimum, maximum]
    Double, // a floating-point number
    LimitedDouble, // ... greater than zero: a set of anything else is ignored
};
void reflect_number(Realm::Internals&, js::Object& prototype, std::string_view property, std::string_view attribute,
    ReflectedNumber, double fallback, double minimum = 0, double maximum = 0);

// HTML's rules for parsing integers, non-negative integers and
// floating-point number values (§2.4.4). Trailing text is ignored; a value
// too large to represent is an error, as the callers' ranges make it.
std::optional<double> parse_html_integer(std::string_view);
std::optional<double> parse_html_non_negative_integer(std::string_view);
std::optional<double> parse_html_double(std::string_view);
// Defines the on<type> handler accessors for these event types on a
// prototype or the global.
void define_event_handlers(Realm::Internals&, js::Object& target, std::span<std::string_view const> types);
// HTML's GlobalEventHandlers (§8.1.8.2): the set every HTML, SVG and MathML
// element, the document and the window expose.
std::span<std::string_view const> global_event_handler_types();
// HTML's WindowEventHandlers: the window's own, which the body and frameset
// elements forward to it.
std::span<std::string_view const> window_event_handler_types();
// The current value of a target's on<type> handler (HTML §8.1.8.1), the
// content attribute compiled when that is what it is; null for none.
js::Value event_handler_of(Realm::Internals&, js::Object* target, std::string_view type);
// Told of every attribute written on an element: a body's or frameset's
// on<type> attribute for a window event becomes the window's handler.
void window_handler_attribute_written(Realm::Internals&, dom::Element&, std::string_view local_name);
// Fires a PromiseRejectionEvent of `type` (unhandledrejection or
// rejectionhandled, HTML §8.1.7.3) at this realm's window for the promise,
// with its result as the reason; true when the page canceled it.
bool notify_rejection(Realm::Internals&, js::PromiseObject&, std::string_view type);
// Told of a details element's open attribute set or removed: queues its
// toggle event task (HTML §4.11.1), one at a time per element, the queued
// one taking the newest state.
void details_open_written(Realm::Internals&, dom::Element&, bool was_open);
// The toggle event task for an element that opened or closed (a details
// element, a popover), coalesced: one queued per element, firing with the
// state it was in before the first change and the one it is in now.
void queue_toggle_event(Realm::Internals&, dom::Element&, bool was_open, bool is_open, dom::Element const* source = nullptr, bool of_dialog = false);
// Popovers (HTML §6.12): told of a popover attribute set, changed or removed
// (an open popover whose kind changed is hidden), and of a subtree leaving
// its document (every open popover in it hidden, without events).
void popover_attribute_written(Realm::Internals&, dom::Element&, std::optional<std::string> const& old_value);
void top_layer_removed(dom::Node& subtree);
// Popovers and dialogs (TopLayer.cpp): what Escape closes, true when there was
// something; the press and the release that close by landing outside, the
// place in CSS px of the window; a dialog's open attribute written; a button's
// command or popover target; and their methods and attributes.
bool close_requested(Realm::Internals&);
void light_dismiss_pressed(Realm::Internals&, dom::Element& target, float x, float y);
void light_dismiss_released(Realm::Internals&, dom::Element& target, float x, float y);
void dialog_open_written(Realm::Internals&, dom::Element& dialog, bool was_open);
void run_invoker(Realm::Internals&, dom::Element& button, dom::Node const& event_target);
void install_top_layer(Realm::Internals&, js::Object& html_element);
// The element an attribute that names one stands for (Aria.cpp): the one a
// script set, else the one its ID finds; and the property that reads and sets it.
void element_reference_written(dom::Element&, std::string_view attribute); // the attribute's own say again
dom::Element* referenced_element(dom::Element&, std::string_view attribute);
void install_element_reference(Realm::Internals&, js::Object& interface, std::string_view property, std::string_view attribute);
// What the media element says of a MIME type (Media.cpp, the answer
// behind canPlayType and isTypeSupported): 0 for no, 1 for maybe, 2 for
// probably.
int media_type_support(std::string_view type);
// The objects hanging off navigator that answer for themselves
// (Navigator.cpp): mediaCapabilities, mediaSession, storage, permissions,
// geolocation, mediaDevices, wakeLock, credentials, and the operations
// getGamepads, share/canShare, setAppBadge/clearAppBadge,
// requestMediaKeySystemAccess.
void install_navigator_objects(Realm::Internals&, js::Object& navigator_prototype);
// Trusted Types (TrustedTypes.cpp): the factory on the global, its policies and
// the three trusted values; the window's and a worker's alike.
void install_trusted_types(Realm::Internals&);
// The code a TrustedScript carries, for eval (HostGetCodeForEval); nothing
// for any other value.
std::optional<std::string> trusted_script_code(js::Value const&);
// Trusted Types' "get Trusted Type compliant attribute value": the value an
// attribute of the element is set to, as a string; nothing when that threw
// (a policy requiring Trusted Types refused it, or the default policy threw).
std::optional<std::string> trusted_attribute_value(Realm::Internals&, dom::Element const&, std::string_view attribute_ns,
    std::string_view local_name, js::Value const& value);
// Whether a value is a TrustedHTML, TrustedScript or TrustedScriptURL.
bool is_trusted_value(js::Value const&);

// An attribute marked [SameObject] (WebIDL): the object `make` builds the
// first time, kept with the realm's roots under `key` and handed out again.
template<typename Make>
js::Object* same_object(Realm::Internals& in, std::string_view key, Make make)
{
    auto const it = in.same_objects.find(std::string(key));
    if (it != in.same_objects.end())
        return it->second;
    js::Object* const made = make();
    in.same_objects.emplace(std::string(key), made);
    return made;
}

// An iterator over nothing, for a set- or map-like interface with nothing
// in it (document.fonts, performance.eventCounts).
Native empty_iterator(js::Interpreter&, js::Value const&, Args);

// Sets one part of a URL as the URL interface's setters do (URL §6.4):
// href, protocol, host, hostname, port, pathname, search, hash, username
// or password. False only for an href that is no URL, which leaves the
// URL as it was; a part that cannot be applied leaves it as it was too.
bool apply_url_part(net::Url& target, std::string_view part, std::string const& text);

// Attribute helpers that count as mutations. set_attribute and
// remove_attribute find the first attribute by its qualified name, in any
// namespace (DOM §4.9), and set_attribute appends one in no namespace when
// there is none. The NS forms find it by namespace and local name, "" being
// no namespace; an attribute set_attribute_ns finds keeps its prefix.
void set_attribute(Realm::Internals&, dom::Element&, std::string_view name, std::string value);
bool remove_attribute(Realm::Internals&, dom::Element&, std::string_view name);
void set_attribute_ns(Realm::Internals&, dom::Element&, std::string_view namespace_uri, std::string_view prefix, std::string_view local_name,
    std::string value);
bool remove_attribute_ns(Realm::Internals&, dom::Element&, std::string_view namespace_uri, std::string_view local_name);
std::string attribute_or_empty(dom::Element const&, std::string_view name);

// Attr objects and the NamedNodeMap (Attributes.cpp). The element's one live
// map; the Attr object of its attribute at an index, the same one each time
// while the attribute lasts; an Attr of no element (createAttribute); what
// erasing an attribute tells the map, so its Attr keeps the value and has no
// owner; the Attr operations of Element and the map; the members.
js::Value attributes_of(Realm::Internals&, dom::Element&);
js::Value attribute_node(Realm::Internals&, dom::Element&, std::size_t index);
js::Value new_attr(Realm::Internals&, std::string namespace_uri, std::string prefix, std::string local_name, std::string value);
void attribute_let_go(dom::Element&, std::string_view namespace_uri, std::string_view local_name, std::string const& old_value);
Native set_attribute_node(Realm::Internals&, dom::Element&, js::Value const& attr);
Native remove_attribute_node(Realm::Internals&, dom::Element&, js::Value const& attr);
void install_attributes(Realm::Internals&, js::Object& attr_prototype, js::Object& map_prototype);
// elementFromPoint / elementsFromPoint of a document or a shadow root
// (Document.cpp): `all` for the list.
Native from_point(Realm::Internals&, dom::Node& scope, Args, bool all);
// A new Range that starts and ends at one place, and the box a caret there
// has: null where nothing is laid out (Range.cpp).
js::Value collapsed_range(Realm::Internals&, dom::Node&, std::uint32_t offset);
js::Value caret_box(Realm::Internals&, dom::Node&, std::uint32_t offset);

// Whether a MIME type's essence is a JavaScript MIME type (Realm.cpp).
bool is_javascript_type(std::string_view essence);
// ASCII lowercase / uppercase copies.
std::string ascii_lower(std::string_view);
std::string ascii_upper(std::string_view);
// WebIDL's unsigned long of a number: NaN and the infinities are 0, the rest
// truncated and taken modulo 2^32.
std::uint32_t to_unsigned_long(double);
// The HTML "space characters" split of a token list attribute.
std::vector<std::string> split_tokens(std::string_view);
// A random UUID in its string form (Window.cpp).
std::string random_uuid();
std::string join_tokens(std::vector<std::string> const&);

// The origin a script reads off a URL (URL.origin, a link's origin): the
// URL Standard's, under which an extension's scheme has none; to an
// extension's own scripts such an address has the origin its documents do.
inline std::string url_origin_text(Realm::Internals& in, net::Url const& url)
{
    return in.hooks.extension ? url.serialize_origin() : url.serialize_standard_origin();
}

}
