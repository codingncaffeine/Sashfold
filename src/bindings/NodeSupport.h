#pragma once

// Shared by the node binding files: the tree algorithms (DOM §4.2) the
// natives call, and the small accessor templates that keep each native to
// its own logic.

#include "bindings/Internal.h"
#include "css/Selector.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::bindings {

// --- Tree helpers -----------------------------------------------------------------

dom::Node* next_sibling_of(dom::Node const& node);
dom::Element* first_element_child(dom::Node const& node);
dom::Element* last_element_child(dom::Node const& node);
dom::Element* next_element_sibling(dom::Node const& node);
dom::Element* previous_element_sibling(dom::Node const& node);
std::vector<dom::Node*> element_children(dom::Node const& node);
bool is_inclusive_ancestor(dom::Node const& ancestor, dom::Node const& node);
// True when `a` comes before `b` in tree order (both under one root).
bool precedes_in_tree_order(dom::Node const& a, dom::Node const& b);
// Every descendant in tree order, the node itself excluded.
void collect_descendants(dom::Node& node, std::vector<dom::Node*>& out);
// The children a template shows to scripts: its content fragment.
dom::Node& content_container(dom::Element& element);
dom::Element* element_by_id(dom::Node& root, std::string_view id);
dom::Element* body_element(dom::Document& document);
dom::Element* head_element(dom::Document& document);
dom::Element* document_element(dom::Document& document);
// The HTML tag name as tagName spells it: uppercase for HTML elements.
std::string tag_name_of(dom::Element const& element);
std::string node_name_of(dom::Node const& node);

// --- Names --------------------------------------------------------------------------

// DOM §1.4 "validate and extract": a namespace, prefix and local name from a
// qualified name, for an element's name when `element`, else an attribute's;
// or the name of the DOMException to throw when they are not valid.
struct ExtractedName {
    std::string namespace_uri; // "" for null
    std::string prefix; // "" for null
    std::string local_name;
    std::string_view error; // "" when valid
};
ExtractedName validate_and_extract(std::string namespace_uri, std::string const& qualified_name, bool element = false);
// lookupNamespaceURI, lookupPrefix and isDefaultNamespace (DOM §4.4), asked of
// the element a node looks its namespaces up from: itself, a document's
// document element, an attribute's owner, or a parent; null when it has none.
enum class NamespaceQuestion { Uri, Prefix, IsDefault };
Native answer_namespace(Realm::Internals&, dom::Element const*, NamespaceQuestion, Args);
// A document of the realm's that no window shows, for a script to have.
dom::Document& new_extra_document(Realm::Internals&);

// --- Arguments and character data -----------------------------------------------------

// A node argument, or a TypeError naming the parameter.
std::optional<dom::Node*> node_argument(Realm::Internals&, Args, std::size_t index, std::string_view method);
// Text (CDATA sections too), Comment and ProcessingInstruction: the nodes
// with data (DOM §4.10), and that data.
bool is_character_data(dom::Node const&);
std::string const& character_data(dom::Node const&);
std::u16string data_units(dom::Node const&);
// DOM §4.10 "replace data": `count` code units at `offset`, which the caller
// has checked, replaced by `data`, and the live ranges in the node moved to
// match. Counts as a mutation.
void replace_data(Realm::Internals&, dom::Node&, std::size_t offset, std::size_t count, std::u16string_view data);
// The whole of the data replaced: the data, nodeValue and textContent setters.
void set_data(Realm::Internals&, dom::Node&, std::u16string_view units);
// DOM §4.11 "split a Text node" at an offset no longer than its length: the
// new node, inserted after it when it has a parent.
dom::Text* split_text(Realm::Internals&, dom::Text&, std::size_t offset);
// A new live range at (container, 0) (Range.cpp).
js::Value new_range(Realm::Internals&, dom::Node& container);
// What the selection and the editing commands share with Range.cpp: a live
// Range object's boundaries (null for anything else), new Range and
// StaticRange objects, the order of two boundary points in one tree (-1, 0,
// 1), a node's length, the text in a range, deleteContents() and insertNode()
// (undefined, or the thrown exception), and whether a node is inside a range —
// wholly, or with `partly` in any part.
dom::Range* live_range_of(js::Value const&);
js::Object* make_live_range(Realm::Internals&, dom::Node& start, std::uint32_t start_offset, dom::Node& end, std::uint32_t end_offset);
js::Object* make_static_range(Realm::Internals&, dom::Node& start, std::uint32_t start_offset, dom::Node& end, std::uint32_t end_offset);
int compare_points(dom::Node const& a, std::uint32_t a_offset, dom::Node const& b, std::uint32_t b_offset);
std::uint32_t boundary_length(dom::Node const&);
std::string text_in_range(dom::Range const&);
// The text a reader selected with it: what of it is shown and may be
// selected, which is what a selection says it is and what is copied.
std::string selected_text(Realm::Internals&, dom::Range const&);
// The element's text as it is rendered, or its text content when it is not:
// innerText and outerText (InnerText.cpp).
std::string rendered_text(Realm::Internals&, dom::Element const&);
// And their setters: the text in the element or in its place, a <br> for
// each line break; undefined, or the thrown exception.
Native set_inner_text(Realm::Internals&, dom::Element&, std::string_view text);
Native set_outer_text(Realm::Internals&, dom::Element&, std::string_view text);
Native delete_range_contents(Realm::Internals&, dom::Range&);
Native insert_at_range(Realm::Internals&, dom::Range&, dom::Node&);
// extractContents(): a fragment of what was in the range, the nodes it cut
// through copied; nullopt when an exception was thrown.
std::optional<dom::Node*> extract_range_contents(Realm::Internals&, dom::Range&);
// cloneContents(): a fragment copied out of the range.
std::optional<dom::Node*> clone_range_contents(Realm::Internals&, dom::Range const&);
bool range_contains_node(dom::Range const&, dom::Node const&, bool partly);
// document.createTreeWalker and createNodeIterator (Traversal.cpp): the
// root, whatToShow and the filter, as the arguments give them.
Native new_tree_walker(Realm::Internals&, Args);
Native new_node_iterator(Realm::Internals&, Args);

// --- Mutation (each counts as one) --------------------------------------------------

// DOM §4.2.3 "ensure pre-insertion validity", or with `replacing` the checks
// replacing `child` makes before anything is removed: undefined, or the
// thrown HierarchyRequestError or NotFoundError.
Native ensure_pre_insertion_validity(Realm::Internals&, dom::Node& parent, dom::Node& node, dom::Node* child, bool replacing = false);
// DOM §4.2.3 pre-insert: validity, adoption, a fragment's children moved
// one by one, and inserted scripts prepared. Returns the wrapper of `node`,
// or the thrown exception.
Native pre_insert(Realm::Internals&, dom::Node& parent, dom::Node& node, dom::Node* child);
void remove_node(Realm::Internals&, dom::Node& node);
// Replaces the children of `parent` with the children parsed from `markup`
// in the context of `context` (innerHTML).
// With `declarative_shadow_roots` a `<template shadowrootmode>` in the markup
// makes a shadow root, the context's own included (setHTMLUnsafe).
void replace_children_with_markup(Realm::Internals&, dom::Node& parent, dom::Element& context, std::string_view markup,
    bool declarative_shadow_roots = false);
// Parses `markup` in `context` and returns the children, adopted into
// context's document and detached; scripts among them never run, unless
// `scripts_started` is false, when they run once inserted.
std::vector<dom::Node*> parse_markup(Realm::Internals&, dom::Element& context, std::string_view markup, bool scripts_started = true,
    bool declarative_shadow_roots = false);
void replace_children_with_text(Realm::Internals&, dom::Node& parent, std::string_view text);
// The same with nodes of the parent's document that are in no tree yet:
// text and elements that nothing happens to when they go in.
void replace_children_with(Realm::Internals&, dom::Node& parent, std::vector<dom::Node*> const& nodes);
dom::Node* clone_node(Realm::Internals&, dom::Node const& node, bool deep);
// The cloning steps of a script element (HTML §4.12.1): a copy of one that
// had started has started too, and so never runs. For a clone made of
// `source`, subtree for subtree.
void copy_element_state(Realm::Internals&, dom::Node const& source, dom::Node const& clone);

// --- Selectors ----------------------------------------------------------------------

// Parses a selector string, throwing a SyntaxError DOMException when it is
// invalid. nullopt = thrown.
std::optional<css::SelectorList> parse_selector(Realm::Internals&, std::string_view text);
std::vector<dom::Node*> query_all(dom::Node& root, css::SelectorList const& list, bool first_only);

// --- Accessor templates --------------------------------------------------------------
//
// Each gives a member its receiver as the node, element or document it is,
// and is itself a plain function when what it is given captures nothing —
// which is what lets the member be a description until a script asks for
// its function (Internal.h, define_plain_attribute). A reader or body that
// does capture keeps a closure, as before.

template<typename Read>
Native read_node(js::Interpreter& interpreter, js::Value const& this_value, Read const& read)
{
    std::optional<dom::Node*> const node = this_node(interpreter, this_value);
    if (!node)
        return std::nullopt;
    return read(internals_of(interpreter), **node);
}

template<typename Write>
Native write_node(js::Interpreter& interpreter, js::Value const& this_value, Args args, Write const& write)
{
    std::optional<dom::Node*> const node = this_node(interpreter, this_value);
    if (!node)
        return std::nullopt;
    return write(internals_of(interpreter), **node, js::argument(args, 0));
}

template<typename Body>
Native call_node(js::Interpreter& interpreter, js::Value const& this_value, Args args, Body const& body)
{
    std::optional<dom::Node*> const node = this_node(interpreter, this_value);
    if (!node)
        return std::nullopt;
    return body(internals_of(interpreter), **node, args);
}

template<typename Read>
Native read_element(js::Interpreter& interpreter, js::Value const& this_value, Read const& read)
{
    std::optional<dom::Element*> const element = this_element(interpreter, this_value);
    if (!element)
        return std::nullopt;
    return read(internals_of(interpreter), **element);
}

template<typename Write>
Native write_element(js::Interpreter& interpreter, js::Value const& this_value, Args args, Write const& write)
{
    std::optional<dom::Element*> const element = this_element(interpreter, this_value);
    if (!element)
        return std::nullopt;
    return write(internals_of(interpreter), **element, js::argument(args, 0));
}

template<typename Body>
Native call_element(js::Interpreter& interpreter, js::Value const& this_value, Args args, Body const& body)
{
    std::optional<dom::Element*> const element = this_element(interpreter, this_value);
    if (!element)
        return std::nullopt;
    return body(internals_of(interpreter), **element, args);
}

template<typename Read>
Native read_document(js::Interpreter& interpreter, js::Value const& this_value, Read const& read)
{
    std::optional<dom::Document*> const document = this_document(interpreter, this_value);
    if (!document)
        return std::nullopt;
    return read(internals_of(interpreter), **document);
}

template<typename Write>
Native write_document(js::Interpreter& interpreter, js::Value const& this_value, Args args, Write const& write)
{
    std::optional<dom::Document*> const document = this_document(interpreter, this_value);
    if (!document)
        return std::nullopt;
    return write(internals_of(interpreter), **document, js::argument(args, 0));
}

template<typename Body>
Native call_document(js::Interpreter& interpreter, js::Value const& this_value, Args args, Body const& body)
{
    std::optional<dom::Document*> const document = this_document(interpreter, this_value);
    if (!document)
        return std::nullopt;
    return body(internals_of(interpreter), **document, args);
}

template<typename Read>
void node_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read)
{
    if constexpr (Stateless<Read>) {
        define_getter(in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_node(interpreter, this_value, Read {}); });
    } else {
        define_getter(in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_node(interpreter, this_value, read); });
    }
}

template<typename Read, typename Write>
void node_accessor(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read, Write write)
{
    if constexpr (Stateless<Read> && Stateless<Write>) {
        define_getter(
            in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_node(interpreter, this_value, Read {}); },
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return write_node(interpreter, this_value, args, Write {});
            });
    } else {
        define_getter(
            in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_node(interpreter, this_value, read); },
            [write](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return write_node(interpreter, this_value, args, write);
            });
    }
}

// (An interface's operation runs in the realm of the object it is called
// on: define_operation says so for every one.)
template<typename Body>
void node_method(Realm::Internals& in, js::Object& prototype, std::string_view name, int length, Body body)
{
    if constexpr (Stateless<Body>) {
        define_operation(in.interpreter, prototype, name, length,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_node(interpreter, this_value, args, Body {});
            });
    } else {
        define_operation(in.interpreter, prototype, name, length,
            [body](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_node(interpreter, this_value, args, body);
            });
    }
}

template<typename Read>
void element_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read)
{
    if constexpr (Stateless<Read>) {
        define_getter(in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_element(interpreter, this_value, Read {}); });
    } else {
        define_getter(in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_element(interpreter, this_value, read); });
    }
}

template<typename Read, typename Write>
void element_accessor(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read, Write write)
{
    if constexpr (Stateless<Read> && Stateless<Write>) {
        define_getter(
            in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_element(interpreter, this_value, Read {}); },
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return write_element(interpreter, this_value, args, Write {});
            });
    } else {
        define_getter(
            in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_element(interpreter, this_value, read); },
            [write](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return write_element(interpreter, this_value, args, write);
            });
    }
}

// An attribute declared [PutForwards=forward] (WebIDL §3.7.8): reading it
// gives an object, and assigning to it assigns to that object's `forward`
// instead — `el.style = "color: red"` is `el.style.cssText = "color: red"`.
// Without the setter the assignment fails, and in strict code it throws.
template<typename Read>
void element_forwarding_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read, std::string_view forward)
{
    define_getter(
        in, prototype, name,
        [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_element(interpreter, this_value, read); },
        [read, forward = std::string(forward), name = std::string(name)](
            js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
            std::optional<dom::Element*> const element = this_element(interpreter, this_value);
            if (!element)
                return std::nullopt;
            Native const target = read(internals_of(interpreter), **element);
            if (!target)
                return std::nullopt;
            if (!target->is_object())
                return interpreter.throw_type_error("Cannot forward an assignment to '" + name + "'");
            js::Interpreter::Roots const roots(interpreter);
            interpreter.root(*target);
            if (!interpreter.set(*target->as_object(), interpreter.key(forward), js::argument(args, 0), false))
                return std::nullopt;
            return js::Value::undefined();
        });
}

template<typename Body>
void element_method(Realm::Internals& in, js::Object& prototype, std::string_view name, int length, Body body)
{
    if constexpr (Stateless<Body>) {
        define_operation(in.interpreter, prototype, name, length,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_element(interpreter, this_value, args, Body {});
            });
    } else {
        define_operation(in.interpreter, prototype, name, length,
            [body](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_element(interpreter, this_value, args, body);
            });
    }
}

template<typename Read>
void document_getter(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read)
{
    if constexpr (Stateless<Read>) {
        define_getter(in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_document(interpreter, this_value, Read {}); });
    } else {
        define_getter(in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_document(interpreter, this_value, read); });
    }
}

template<typename Read, typename Write>
void document_accessor(Realm::Internals& in, js::Object& prototype, std::string_view name, Read read, Write write)
{
    if constexpr (Stateless<Read> && Stateless<Write>) {
        define_getter(
            in, prototype, name,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_document(interpreter, this_value, Read {}); },
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return write_document(interpreter, this_value, args, Write {});
            });
    } else {
        define_getter(
            in, prototype, name,
            [read](js::Interpreter& interpreter, js::Value const& this_value, Args) -> Native { return read_document(interpreter, this_value, read); },
            [write](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return write_document(interpreter, this_value, args, write);
            });
    }
}

template<typename Body>
void document_method(Realm::Internals& in, js::Object& prototype, std::string_view name, int length, Body body)
{
    if constexpr (Stateless<Body>) {
        define_operation(in.interpreter, prototype, name, length,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_document(interpreter, this_value, args, Body {});
            });
    } else {
        define_operation(in.interpreter, prototype, name, length,
            [body](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_document(interpreter, this_value, args, body);
            });
    }
}

// The same two for an operation of Promise type: a wrong receiver or too
// few arguments is a rejection, not a throw.
template<typename Body>
void element_promise_method(Realm::Internals& in, js::Object& prototype, std::string_view name, int length, Body body)
{
    if constexpr (Stateless<Body>) {
        define_promise_operation(in.interpreter, prototype, name, length,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_element(interpreter, this_value, args, Body {});
            });
    } else {
        define_promise_operation(in.interpreter, prototype, name, length,
            [body](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_element(interpreter, this_value, args, body);
            });
    }
}

template<typename Body>
void document_promise_method(Realm::Internals& in, js::Object& prototype, std::string_view name, int length, Body body)
{
    if constexpr (Stateless<Body>) {
        define_promise_operation(in.interpreter, prototype, name, length,
            [](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_document(interpreter, this_value, args, Body {});
            });
    } else {
        define_promise_operation(in.interpreter, prototype, name, length,
            [body](js::Interpreter& interpreter, js::Value const& this_value, Args args) -> Native {
                return call_document(interpreter, this_value, args, body);
            });
    }
}

// A DOMRect for a box in client coordinates.
js::Value make_rect(Realm::Internals&, double x, double y, double width, double height);
js::Value make_rect(Realm::Internals&, LayoutBox const& box);
// An element's box as the client sees it (page box less the scroll).
std::optional<LayoutBox> client_box(Realm::Internals&, dom::Element const&);

// The second half of install_nodes: the HTML element interfaces (HtmlElements.cpp).
void install_options_collection(Realm::Internals&, js::Object& prototype);
void install_html_elements(Realm::Internals&, js::Object& html_element_prototype);
// The Document interface (Document.cpp).
void install_document(Realm::Internals&, js::Object& node_prototype);

}
