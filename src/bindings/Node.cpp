#include "bindings/NodeSupport.h"
#include "core/TraceClock.h"

// The Node, Element and CharacterData interfaces (DOM §4), the tree
// algorithms behind them, NodeList and HTMLCollection, and DOMRect. The
// HTML element interfaces and Document are in their own files.

#include "core/Unicode.h"
#include "css/Parser.h"
#include "dom/Forms.h"
#include "html/DocumentBase.h"
#include "html/Serializer.h"
#include "html/TreeBuilder.h"
#include "svg/Svg.h"

#include <cstdlib>
#include <iostream>
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::bindings {

// --- Tree helpers -----------------------------------------------------------------------

dom::Node* next_sibling_of(dom::Node const& node)
{
    dom::Node const* parent = node.parent();
    if (!parent)
        return nullptr;
    auto const& siblings = parent->children();
    auto const it = std::find(siblings.begin(), siblings.end(), &node);
    if (it == siblings.end() || it + 1 == siblings.end())
        return nullptr;
    return *(it + 1);
}

dom::Element* first_element_child(dom::Node const& node)
{
    for (dom::Node* child : node.children()) {
        if (child->is_element())
            return static_cast<dom::Element*>(child);
    }
    return nullptr;
}

dom::Element* last_element_child(dom::Node const& node)
{
    auto const& children = node.children();
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
        if ((*it)->is_element())
            return static_cast<dom::Element*>(*it);
    }
    return nullptr;
}

dom::Element* next_element_sibling(dom::Node const& node)
{
    for (dom::Node* sibling = next_sibling_of(node); sibling; sibling = next_sibling_of(*sibling)) {
        if (sibling->is_element())
            return static_cast<dom::Element*>(sibling);
    }
    return nullptr;
}

dom::Element* previous_element_sibling(dom::Node const& node)
{
    for (dom::Node* sibling = node.previous_sibling(); sibling; sibling = sibling->previous_sibling()) {
        if (sibling->is_element())
            return static_cast<dom::Element*>(sibling);
    }
    return nullptr;
}

std::vector<dom::Node*> element_children(dom::Node const& node)
{
    std::vector<dom::Node*> out;
    for (dom::Node* child : node.children()) {
        if (child->is_element())
            out.push_back(child);
    }
    return out;
}

bool is_inclusive_ancestor(dom::Node const& ancestor, dom::Node const& node)
{
    for (dom::Node const* current = &node; current; current = current->parent()) {
        if (current == &ancestor)
            return true;
    }
    return false;
}

bool precedes_in_tree_order(dom::Node const& a, dom::Node const& b)
{
    std::vector<dom::Node const*> chain_a;
    for (dom::Node const* n = &a; n; n = n->parent())
        chain_a.push_back(n);
    std::vector<dom::Node const*> chain_b;
    for (dom::Node const* n = &b; n; n = n->parent())
        chain_b.push_back(n);
    // From the roots down to the first place the chains differ.
    std::size_t ia = chain_a.size();
    std::size_t ib = chain_b.size();
    while (ia > 0 && ib > 0 && chain_a[ia - 1] == chain_b[ib - 1]) {
        --ia;
        --ib;
    }
    if (ia == 0)
        return true; // a is an ancestor of b
    if (ib == 0)
        return false;
    dom::Node const* parent = chain_a[ia];
    auto const& siblings = parent->children();
    auto const pos_a = std::find(siblings.begin(), siblings.end(), chain_a[ia - 1]);
    auto const pos_b = std::find(siblings.begin(), siblings.end(), chain_b[ib - 1]);
    return pos_a < pos_b;
}

void collect_descendants(dom::Node& node, std::vector<dom::Node*>& out)
{
    for (dom::Node* child : node.children()) {
        out.push_back(child);
        collect_descendants(*child, out);
    }
}

dom::Node& content_container(dom::Element& element)
{
    if (element.is_html("template")) {
        if (!element.template_content())
            element.set_template_content(element.document().create<dom::DocumentFragment>());
        return *element.template_content();
    }
    return element;
}

dom::Element* element_by_id(dom::Node& root, std::string_view id)
{
    for (dom::Node* child : root.children()) {
        if (child->is_element()) {
            auto* element = static_cast<dom::Element*>(child);
            if (dom::Attr const* attribute = element->find_attribute("id")) {
                if (attribute->value == id)
                    return element;
            }
        }
        if (dom::Element* found = element_by_id(*child, id))
            return found;
    }
    return nullptr;
}

dom::Element* document_element(dom::Document& document)
{
    return first_element_child(document);
}

dom::Element* head_element(dom::Document& document)
{
    dom::Element* html = document_element(document);
    if (!html || !html->is_html("html"))
        return nullptr;
    for (dom::Node* child : html->children()) {
        if (child->is_element() && static_cast<dom::Element*>(child)->is_html("head"))
            return static_cast<dom::Element*>(child);
    }
    return nullptr;
}

dom::Element* body_element(dom::Document& document)
{
    dom::Element* html = document_element(document);
    if (!html || !html->is_html("html"))
        return nullptr;
    for (dom::Node* child : html->children()) {
        if (!child->is_element())
            continue;
        auto* element = static_cast<dom::Element*>(child);
        if (element->is_html("body") || element->is_html("frameset"))
            return element;
    }
    return nullptr;
}

std::string tag_name_of(dom::Element const& element)
{
    std::string name = element.qualified_name();
    return element.is_html() && !element.document().xml ? ascii_upper(name) : name;
}

std::string node_name_of(dom::Node const& node)
{
    switch (node.type()) {
    case dom::NodeType::Element:
        return tag_name_of(static_cast<dom::Element const&>(node));
    case dom::NodeType::Text:
        return static_cast<dom::Text const&>(node).cdata_section ? "#cdata-section" : "#text";
    case dom::NodeType::Comment:
        return "#comment";
    case dom::NodeType::ProcessingInstruction:
        return static_cast<dom::ProcessingInstruction const&>(node).target;
    case dom::NodeType::Document:
        return "#document";
    case dom::NodeType::DocumentFragment:
        return "#document-fragment";
    case dom::NodeType::DocumentType:
        return static_cast<dom::DocumentType const&>(node).name;
    }
    return "";
}

// --- Mutation ---------------------------------------------------------------------------

namespace {

void collect_scripts(dom::Node& node, std::vector<dom::Element*>& out)
{
    if (node.is_element()) {
        auto& element = static_cast<dom::Element&>(node);
        if (element.is_html("script"))
            out.push_back(&element);
        // A host's shadow tree comes with it.
        if (dom::ShadowRoot* const shadow = element.shadow_root())
            collect_scripts(*shadow, out);
    }
    for (dom::Node* child : node.children())
        collect_scripts(*child, out);
}

void insert_one(Realm::Internals& in, dom::Node& parent, dom::Node& node, dom::Node* reference)
{
    // A node moved out of a tree takes its frames down with it (the removing
    // steps), before it is adopted and inserted.
    dom::Node* const left_behind = node.parent();
    std::vector<dom::Node*> const moved { &node };
    bool const was_connected = left_behind != nullptr && node.is_connected();
    if (left_behind != nullptr) {
        in.frames_removed(node);
        mutation_children_changed(in, *left_behind, {}, moved, node.previous_sibling(), next_sibling_of(node));
    }
    in.adopt_into(parent.document(), node);
    parent.insert_before(node, reference);
    // Built outside the document and kept there, nothing is drawn of it: a
    // host lays nothing out again for it.
    if (was_connected || parent.is_connected())
        in.realm.note_mutation();
    // Taken out of the document on its way here: its custom elements are
    // told so before they are told where they are now.
    if (was_connected)
        custom_elements_removed(in, node);
    mutation_children_changed(in, parent, moved, {}, node.previous_sibling(), next_sibling_of(node));
    // SASHFOLD_INSERT_TRACE=<local name>: every insertion of an element of
    // that name, where it went and the functions that were running — the
    // instrument for a page that builds a part of itself twice.
    static char const* const traced = std::getenv("SASHFOLD_INSERT_TRACE");
    if (traced != nullptr && traced[0] != '\0' && node.is_element() && static_cast<dom::Element&>(node).local_name() == traced) {
        auto const name_of = [](dom::Node const& n) {
            if (!n.is_element())
                return std::string("#") + (n.is_text() ? "text" : "node");
            auto const& e = static_cast<dom::Element const&>(n);
            std::string name = e.local_name();
            if (dom::Attr const* const id = e.find_attribute("id"))
                name += "#" + id->value;
            return name;
        };
        std::string where = in.interpreter.stack_text(js::Value::undefined());
        if (std::size_t const first_line_end = where.find('\n'); first_line_end != std::string::npos)
            where = where.substr(first_line_end);
        for (std::size_t here = where.find("\n    at "); here != std::string::npos; here = where.find("\n    at ", here))
            where.replace(here, 8, "  <- ");
        // The first class token naming a content id below the node, for a
        // page that labels its items that way.
        std::string label;
        std::vector<dom::Node const*> pending { &node };
        while (!pending.empty() && label.empty()) {
            dom::Node const* const at = pending.back();
            pending.pop_back();
            if (at->is_element()) {
                if (dom::Attr const* const classes = static_cast<dom::Element const&>(*at).find_attribute("class")) {
                    if (std::size_t const found = classes->value.find("content-id-"); found != std::string::npos)
                        label = classes->value.substr(found, classes->value.find(' ', found) - found);
                }
            }
            for (dom::Node const* child : at->children())
                pending.push_back(child);
        }
        std::cerr << "inserted: " << trace_stamp() << name_of(node) << "@" << static_cast<void const*>(&node) << (label.empty() ? "" : " " + label)
                  << " into " << name_of(parent) << "@" << static_cast<void const*>(&parent) << " (now " << parent.children().size() << " children) after "
                  << (node.previous_sibling() ? name_of(*node.previous_sibling()) : std::string("nothing"))
                  << (left_behind != nullptr ? " (moved from " + name_of(*left_behind) + "@" + std::to_string(reinterpret_cast<std::uintptr_t>(left_behind)) + ")" : "")
                  << where << "\n";
    }
    // A script element inserted into the document runs (§4.12.1, the
    // insertion steps), unless it was already started — a fragment's are;
    // an iframe inserted navigates, in a task after the script.
    if (parent.is_connected()) {
        std::vector<dom::Element*> scripts;
        collect_scripts(node, scripts);
        // As the document's own script, whoever put it there: a script
        // element an extension's world inserts runs in the page, with the
        // page's globals and none of the world's.
        for (dom::Element* script : scripts)
            in.main_world().run_inserted_script(*script, in);
        in.frames_inserted(node);
        custom_elements_inserted(in, node);
        note_autofocus_candidates(in, node);
    } else if (node.is_element() && static_cast<dom::Element&>(node).is_html("source")) {
        media_inserted(in, static_cast<dom::Element&>(node));
    }
    // An <img> put into a <picture> chooses its picture again (HTML
    // §4.8.4.3.5, a relevant mutation).
    if (node.is_element() && static_cast<dom::Element&>(node).is_html("img") && parent.is_element()
        && static_cast<dom::Element&>(parent).is_html("picture"))
        image_source_changed(in, static_cast<dom::Element&>(node));
    dom::Node* const moved_node = &node;
    form_associated_tree_changed(in, { &moved_node, 1 });
}

} // namespace

Native ensure_pre_insertion_validity(Realm::Internals& in, dom::Node& parent, dom::Node& node, dom::Node* child, bool replacing)
{
    dom::NodeType const parent_type = parent.type();
    if (parent_type != dom::NodeType::Document && parent_type != dom::NodeType::DocumentFragment && parent_type != dom::NodeType::Element)
        return in.throw_dom_exception("HierarchyRequestError", "This node type does not support this method");
    // A host-including inclusive ancestor (DOM §4.2.3): the way up from
    // the parent goes out of a shadow tree to its host.
    for (dom::Node const* up = &parent; up != nullptr; up = up->parent_or_host()) {
        if (up == &node)
            return in.throw_dom_exception("HierarchyRequestError", "The new child element contains the parent");
    }
    if (child && child->parent() != &parent)
        return in.throw_dom_exception("NotFoundError", "The node before which the new node is to be inserted is not a child of this node");
    if (node.type() == dom::NodeType::Document)
        return in.throw_dom_exception("HierarchyRequestError", "Nodes of type '#document' may not be inserted inside nodes of this type");
    if (node.type() == dom::NodeType::Text && parent_type == dom::NodeType::Document)
        return in.throw_dom_exception("HierarchyRequestError", "Nodes of type '#text' may not be inserted inside nodes of type '#document'");
    if (node.type() == dom::NodeType::DocumentType && parent_type != dom::NodeType::Document)
        return in.throw_dom_exception("HierarchyRequestError", "Nodes of type 'DocumentType' may not be inserted inside nodes of this type");
    // A document holds one element and one doctype, the doctype first.
    if (parent_type == dom::NodeType::Document) {
        auto const& siblings = parent.children();
        auto const is_element = [](dom::Node const* candidate) { return candidate->is_element(); };
        auto const is_doctype = [](dom::Node const* candidate) { return candidate->type() == dom::NodeType::DocumentType; };
        // The child a replacement takes the place of does not count.
        auto const other_than_replaced = [&](dom::Node const* candidate) { return !(replacing && candidate == child); };
        bool const has_element = std::any_of(siblings.begin(), siblings.end(),
            [&](dom::Node const* candidate) { return is_element(candidate) && other_than_replaced(candidate); });
        auto const child_at = child ? std::find(siblings.begin(), siblings.end(), child) : siblings.end();
        bool const doctype_after_child = child && child_at != siblings.end() && std::any_of(child_at + 1, siblings.end(), is_doctype);
        bool const child_is_doctype = !replacing && child && child->type() == dom::NodeType::DocumentType;
        bool refused = false;
        switch (node.type()) {
        case dom::NodeType::DocumentFragment: {
            auto const& inserted = node.children();
            auto const elements = std::count_if(inserted.begin(), inserted.end(), is_element);
            bool const text = std::any_of(inserted.begin(), inserted.end(), [](dom::Node const* candidate) { return candidate->is_text(); });
            refused = elements > 1 || text || (elements == 1 && (has_element || child_is_doctype || doctype_after_child));
            break;
        }
        case dom::NodeType::Element:
            refused = has_element || child_is_doctype || doctype_after_child;
            break;
        case dom::NodeType::DocumentType:
            refused = std::any_of(siblings.begin(), siblings.end(),
                          [&](dom::Node const* candidate) { return is_doctype(candidate) && other_than_replaced(candidate); })
                || (child && std::any_of(siblings.begin(), child_at, is_element)) || (!child && has_element);
            break;
        default:
            break;
        }
        if (refused)
            return in.throw_dom_exception("HierarchyRequestError", "A document holds one element and one doctype, the doctype first");
    }
    return js::Value::undefined();
}

Native pre_insert(Realm::Internals& in, dom::Node& parent, dom::Node& node, dom::Node* child)
{
    if (!ensure_pre_insertion_validity(in, parent, node, child))
        return std::nullopt;
    dom::Node* reference = child;
    if (reference == &node)
        reference = next_sibling_of(node);
    // Rooted: an inserted script may run below, and a fragment's wrapper is
    // reachable from nothing else once its children have moved.
    js::Interpreter::Roots const roots(in.interpreter);
    js::Value const result = in.interpreter.root(js::Value::object(in.wrap(node)));
    if (node.type() == dom::NodeType::DocumentFragment) {
        std::vector<dom::Node*> const children = node.children();
        for (dom::Node* fragment_child : children)
            insert_one(in, parent, *fragment_child, reference);
        if (!children.empty() && parent.is_connected())
            in.realm.note_mutation();
    } else {
        insert_one(in, parent, node, reference);
    }
    return result;
}

void remove_node(Realm::Internals& in, dom::Node& node)
{
    if (!node.parent())
        return;
    bool const was_connected = node.is_connected();
    dom::Node* const parent = node.parent();
    dom::Node* const previous = node.previous_sibling();
    dom::Node* const next = next_sibling_of(node);
    in.frames_removed(node);
    node.remove();
    if (was_connected)
        custom_elements_removed(in, node);
    if (parent != nullptr)
        mutation_children_changed(in, *parent, {}, { &node }, previous, next);
    if (was_connected)
        in.realm.note_mutation();
    dom::Node* const removed = &node;
    form_associated_tree_changed(in, { &removed, 1 });
}

std::vector<dom::Node*> parse_markup(Realm::Internals& in, dom::Element& context, std::string_view markup, bool scripts_started,
    bool declarative_shadow_roots)
{
    html::FragmentParseResult result = html::parse_fragment(decode_utf8(markup), context.namespace_uri(),
        context.local_name(), true, declarative_shadow_roots, context.shadow_root() != nullptr);
    std::vector<dom::Node*> children;
    if (!result.root)
        return children;
    // Scripts created by the fragment parser are already started and
    // never run (§13.4), unless the caller unmarks them.
    auto const take = [&](dom::Node& child) {
        if (scripts_started) {
            std::vector<dom::Element*> scripts;
            collect_scripts(child, scripts);
            for (dom::Element* script : scripts)
                in.main_world().started_scripts.insert(script);
        }
        context.document().adopt(child); // detaches from the parse root too
    };
    // A template for the context itself gave the element that stood in for
    // it a shadow root: the context takes one like it, and its tree.
    if (dom::ShadowRoot* const made = result.context != nullptr ? result.context->shadow_root() : nullptr;
        made != nullptr && made->declarative && context.shadow_root() == nullptr && !custom_element_disables_shadow(in, context)) {
        dom::ShadowRoot& shadow = context.attach_shadow();
        shadow.mode = made->mode;
        shadow.clonable = made->clonable;
        shadow.serializable = made->serializable;
        shadow.delegates_focus = made->delegates_focus;
        shadow.declarative = true;
        shadow.available_to_element_internals = true;
        std::vector<dom::Node*> const tree = made->children();
        for (dom::Node* const child : tree) {
            take(*child);
            shadow.append_child(*child);
        }
        if (shadow.is_connected()) {
            for (dom::Node* const child : tree) {
                in.frames_inserted(*child);
                custom_elements_inserted(in, *child);
            }
        }
    }
    children = result.root->children();
    for (dom::Node* child : children)
        take(*child);
    return children;
}

void replace_children_with_markup(Realm::Internals& in, dom::Node& parent, dom::Element& context, std::string_view markup,
    bool declarative_shadow_roots)
{
    std::vector<dom::Node*> const children = parse_markup(in, context, markup, true, declarative_shadow_roots);
    std::vector<dom::Node*> const old = parent.children();
    bool const was_connected = parent.is_connected();
    for (dom::Node* child : old) {
        in.frames_removed(*child);
        child->remove();
        if (was_connected)
            custom_elements_removed(in, *child);
    }
    for (dom::Node* child : children)
        parent.append_child(*child);
    // One record for the lot: the children of this node were replaced.
    mutation_children_changed(in, parent, children, old, nullptr, nullptr);
    if (parent.is_connected()) {
        for (dom::Node* child : children) {
            in.frames_inserted(*child);
            custom_elements_inserted(in, *child);
        }
    } else if (dom::Node const& root = parent.root(); root.type() != dom::NodeType::DocumentFragment || root.is_shadow_root()) {
        // Out of the document, the elements of defined names are theirs all
        // the same: the fragment is parsed with the context's registry. Not
        // in a template's contents (a fragment here), which belong to no
        // document a class is defined for.
        for (dom::Node* child : children)
            custom_elements_cloned(in, *child);
    }
    in.realm.note_mutation();
    form_associated_tree_changed(in, old);
    form_associated_tree_changed(in, children);
}

void replace_children_with_text(Realm::Internals& in, dom::Node& parent, std::string_view text)
{
    std::vector<dom::Node*> added;
    if (!text.empty()) {
        dom::Text* node = parent.document().create<dom::Text>();
        node->data = std::string(text);
        added.push_back(node);
    }
    replace_children_with(in, parent, added);
}

void replace_children_with(Realm::Internals& in, dom::Node& parent, std::vector<dom::Node*> const& added)
{
    std::vector<dom::Node*> const old = parent.children();
    bool const was_connected = parent.is_connected();
    for (dom::Node* child : old) {
        in.frames_removed(*child);
        child->remove();
        if (was_connected)
            custom_elements_removed(in, *child);
    }
    for (dom::Node* const node : added)
        parent.append_child(*node);
    // DOM "replace all": one record, when anything went or came.
    if (!old.empty() || !added.empty())
        mutation_children_changed(in, parent, added, old, nullptr, nullptr);
    in.realm.note_mutation();
    form_associated_tree_changed(in, old);
}

void copy_element_state(Realm::Internals& in, dom::Node const& source, dom::Node const& clone)
{
    if (source.is_element() && clone.is_element()) {
        auto const& element = static_cast<dom::Element const&>(source);
        if ((element.is_html("script") || element.is_svg("script")) && !in.started_scripts.contains(static_cast<dom::Element const*>(&clone))) {
            // The realm that ran it is the one of the document it was in.
            Realm::Internals const* const home = in.realm_of(source.document());
            if (in.started_scripts.contains(&element) || (home != nullptr && home->started_scripts.contains(&element)))
                in.started_scripts.insert(static_cast<dom::Element const*>(&clone));
        }
        copy_control_state(in, element, const_cast<dom::Element&>(static_cast<dom::Element const&>(clone)));
    }
    std::vector<dom::Node*> const& from = source.children();
    std::vector<dom::Node*> const& to = clone.children();
    for (std::size_t i = 0; i < from.size() && i < to.size(); ++i)
        copy_element_state(in, *from[i], *to[i]);
}

namespace {

dom::Node* clone_node_alone(Realm::Internals& in, dom::Node const& node, bool deep);

}

dom::Node* clone_node(Realm::Internals& in, dom::Node const& node, bool deep)
{
    dom::Node* const clone = clone_node_alone(in, node, deep);
    if (clone != nullptr)
        copy_element_state(in, node, *clone);
    return clone;
}

namespace {

dom::Node* clone_node_alone(Realm::Internals& in, dom::Node const& node, bool deep)
{
    dom::Document& document = node.document();
    if (node.type() == dom::NodeType::Document) {
        auto const& source = static_cast<dom::Document const&>(node);
        auto clone = std::make_unique<dom::Document>();
        clone->quirks_mode = source.quirks_mode;
        clone->xml = source.xml;
        clone->content_type = &source == in.document ? in.document_content_type : source.content_type;
        if (deep) {
            for (dom::Node const* child : node.children())
                clone->append_child(*dom::clone_subtree(*child, *clone));
        }
        dom::Document* raw = clone.get();
        in.extra_documents.push_back(std::move(clone));
        return raw;
    }
    if (deep)
        return dom::clone_subtree(node, document);
    switch (node.type()) {
    case dom::NodeType::Element: {
        auto const& element = static_cast<dom::Element const&>(node);
        dom::Element* clone = document.create<dom::Element>(element.namespace_uri(), element.local_name());
        clone->set_prefix(element.prefix());
        clone->attributes() = element.attributes();
        dom::clone_shadow_root(element, *clone);
        return clone;
    }
    case dom::NodeType::Text:
    case dom::NodeType::Comment:
    case dom::NodeType::ProcessingInstruction:
    case dom::NodeType::DocumentType:
        return dom::clone_subtree(node, document); // no children to leave out
    case dom::NodeType::DocumentFragment:
    case dom::NodeType::Document:
        break;
    }
    return document.create<dom::DocumentFragment>();
}

} // namespace

// --- Selectors ----------------------------------------------------------------------------

std::optional<css::SelectorList> parse_selector(Realm::Internals& in, std::string_view text)
{
    std::optional<css::SelectorList> list = css::parse_selector_list(css::parse_component_value_list(text));
    if (!list || list->selectors.empty()) {
        in.throw_dom_exception("SyntaxError", "'" + std::string(text) + "' is not a valid selector");
        return std::nullopt;
    }
    return list;
}

// What :scope means in the selectors a node is asked with (DOM §1.3, "scope-
// match a selectors string": the scoping root is the node): an element
// itself, and for a document or a fragment the root element, as with no
// scoping root at all.
class ScopingRoot {
public:
    explicit ScopingRoot(dom::Node const& node)
        : m_before(css::scope_root())
    {
        css::set_scope_root(node.is_element() ? static_cast<dom::Element const*>(&node) : nullptr);
    }
    ~ScopingRoot() { css::set_scope_root(m_before); }
    ScopingRoot(ScopingRoot const&) = delete;
    ScopingRoot& operator=(ScopingRoot const&) = delete;

private:
    dom::Element const* m_before;
};

namespace {

// The elements below `node` in tree order, each matched as the walk reaches
// it; true once `first_only` has its one.
bool gather_matches(dom::Node& node, css::SelectorList const& list, css::SubjectNames const& subjects, bool first_only,
    std::vector<dom::Node*>& out)
{
    for (dom::Node* child : node.children()) {
        if (child->is_element()) {
            auto const& element = *static_cast<dom::Element*>(child);
            if (subjects.may_match(element) && css::matches(list, element)) {
                out.push_back(child);
                if (first_only)
                    return true;
            }
        }
        if (!child->children().empty() && gather_matches(*child, list, subjects, first_only, out))
            return true;
    }
    return false;
}

} // namespace

std::vector<dom::Node*> query_all(dom::Node& root, css::SelectorList const& list, bool first_only)
{
    ScopingRoot const scoping(root);
    std::vector<dom::Node*> out;
    gather_matches(root, list, css::SubjectNames(list), first_only, out);
    return out;
}

// --- Rects ---------------------------------------------------------------------------------

std::optional<LayoutBox> client_box(Realm::Internals& in, dom::Element const& element)
{
    // An element inside an <svg> has no box of its own: its rectangle is its
    // geometry's, through its transforms.
    if (std::optional<LayoutBox> const drawn = svg_client_box(in, element))
        return drawn;
    if (!in.hooks.layout_box)
        return std::nullopt;
    std::optional<LayoutBox> box;
    if (in.boxes_known) {
        if (auto const known = in.boxes_known->find(&element); known != in.boxes_known->end()) {
            box = known->second;
        } else {
            box = in.hooks.layout_box(element);
            in.boxes_known->emplace(&element, box);
        }
    } else {
        box = in.hooks.layout_box(element);
    }
    if (!box)
        return std::nullopt;
    // A client rectangle is of the box as drawn, through its transforms.
    if (box->seen) {
        box->x = (*box->seen)[0];
        box->y = (*box->seen)[1];
        box->width = (*box->seen)[2];
        box->height = (*box->seen)[3];
    }
    if (box->seen)
        box->pieces.clear(); // a transformed box answers with its bounds
    if (in.hooks.scroll_position) {
        std::pair<int, int> const scroll = in.hooks.scroll_position(*in.document);
        box->x -= static_cast<float>(scroll.first);
        box->y -= static_cast<float>(scroll.second);
        for (std::array<float, 4>& piece : box->pieces) {
            piece[0] -= static_cast<float>(scroll.first);
            piece[1] -= static_cast<float>(scroll.second);
        }
    }
    return box;
}


namespace {

// --- Element scrolling (CSSOM View §6) ----------------------------------------------------

// The element whose scrollTop is the page's: the root element in standards
// mode, the body in quirks mode (CSSOM View §6.1, "the scrolling element").
bool scrolls_the_page(Realm::Internals& in, dom::Element const& element)
{
    if (&element.document() != in.document)
        return false;
    bool const quirks = in.document->quirks_mode == dom::QuirksMode::Yes;
    if (element.parent() != nullptr && element.parent()->type() == dom::NodeType::Document)
        return !quirks;
    if (!quirks || !element.is_html("body") || element.parent() == nullptr || !element.parent()->is_element()
        || element.parent()->parent() == nullptr || element.parent()->parent()->type() != dom::NodeType::Document)
        return false;
    // A body that is potentially scrollable, neither it nor the root with a
    // visible overflow, is a scroller of its own.
    if (!in.hooks.computed_style)
        return true;
    // (The viewport has taken the root's overflow, or else the body's, whose
    // style is left visible: one the body still has is its own.)
    css::ComputedStyle const* const own = in.hooks.computed_style(element);
    return !own || own->overflow_x == css::Overflow::Visible || own->overflow_y == css::Overflow::Visible;
}

std::pair<double, double> page_scroll(Realm::Internals& in)
{
    snap_after_layout(in);
    if (!in.hooks.scroll_position)
        return { 0, 0 };
    std::pair<int, int> const at = in.hooks.scroll_position(*in.document);
    return { at.first, at.second };
}

// Where an element's content stands: the page's for the scrolling element,
// its box's for one that scrolls, the origin for anything else.
std::pair<double, double> element_scroll_of(Realm::Internals& in, dom::Element const& element)
{
    if (scrolls_the_page(in, element))
        return page_scroll(in);
    if (!in.hooks.element_scroll)
        return { 0, 0 };
    snap_after_layout(in);
    std::optional<ElementScroll> const at = in.hooks.element_scroll(element);
    return at ? std::pair<double, double> { at->x, at->y } : std::pair<double, double> { 0, 0 };
}

// Moves an element's content (a no-op for one that does not scroll), a side
// not given staying where it is.
void scroll_element_to(Realm::Internals& in, dom::Element const& element, std::optional<double> x, std::optional<double> y,
    ScrollMoves::Behavior behavior = ScrollMoves::Behavior::Auto, layout::SnapIntent intent = layout::SnapIntent::Place)
{
    scroll_to_place(in, scrolls_the_page(in, element) ? nullptr : &element, x, y, behavior, intent);
}

// ScrollToOptions or (x, y), as scrollTo/scroll/scrollBy take them: the
// left and top asked for, each absent when not given.
std::optional<std::pair<std::optional<double>, std::optional<double>>> scroll_arguments(js::Interpreter& interp, Args args)
{
    std::optional<double> left;
    std::optional<double> top;
    js::Value const first = js::argument(args, 0);
    if (args.size() >= 2) {
        std::optional<double> const x = interp.to_number(first);
        std::optional<double> const y = x ? interp.to_number(js::argument(args, 1)) : std::nullopt;
        if (!y)
            return std::nullopt;
        left = std::isnan(*x) ? 0 : *x;
        top = std::isnan(*y) ? 0 : *y;
    } else if (first.is_object()) {
        for (auto const& [name, out] : { std::pair { "left", &left }, std::pair { "top", &top } }) {
            std::optional<js::Value> const value = interp.get(first, name);
            if (!value)
                return std::nullopt;
            if (!value->is_undefined()) {
                std::optional<double> const number = interp.to_number(*value);
                if (!number)
                    return std::nullopt;
                *out = std::isnan(*number) ? 0 : *number;
            }
        }
    }
    return std::pair { left, top };
}

}

// A DOMRectReadOnly or DOMRect: the four numbers in slots, read and written
// through the prototypes' accessors (Geometry Interfaces §4).
class RectObject final : public js::Object {
public:
    RectObject(js::Object* prototype, js::RealmRecord* realm, double left, double top, double w, double h);
    js::RealmRecord* home_realm() const override { return m_realm; }
    void trace(js::Tracer&) override;

    double x;
    double y;
    double width;
    double height;

    // A rectangle that is a view of something an element holds (an SVG
    // viewBox): its numbers are read from there before each read and given
    // back after each write; with no `written`, a write is refused. `owner`
    // lives as long as the rectangle does.
    js::Object* owner = nullptr;
    std::function<std::array<double, 4>()> refresh;
    std::function<void(std::array<double, 4> const&)> written;

private:
    js::RealmRecord* m_realm;
};

js::Value make_bound_rect(Realm::Internals& in, js::Object& owner, std::function<std::array<double, 4>()> read,
    std::function<void(std::array<double, 4> const&)> write)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    RectObject* const rect = interpreter.heap().allocate<RectObject>(in.prototype("DOMRect"), in.realm_record, 0.0, 0.0, 0.0, 0.0);
    rect->owner = &owner;
    rect->refresh = std::move(read);
    rect->written = std::move(write);
    return js::Value::object(rect);
}

js::Value make_rect(Realm::Internals& in, LayoutBox const& box)
{
    return make_rect(in, static_cast<double>(box.x), static_cast<double>(box.y), static_cast<double>(box.width), static_cast<double>(box.height));
}

js::Value make_rect(Realm::Internals& in, double x, double y, double width, double height)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    return js::Value::object(interpreter.heap().allocate<RectObject>(in.prototype("DOMRect"), in.realm_record, x, y, width, height));
}

RectObject::RectObject(js::Object* prototype, js::RealmRecord* realm, double left, double top, double w, double h)
    : Object(prototype)
    , x(left)
    , y(top)
    , width(w)
    , height(h)
    , m_realm(realm)
{
}

void RectObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(m_realm);
    if (owner)
        tracer.visit(owner);
}

// --- Argument helpers ---------------------------------------------------------------------

// A node argument, or a TypeError naming the parameter.
std::optional<dom::Node*> node_argument(Realm::Internals& in, Args args, std::size_t index, std::string_view method)
{
    js::Value const value = js::argument(args, index);
    NodeWrapper* wrapper = in.wrapper_of(value);
    if (!wrapper)
        return in.interpreter.throw_type_error("Failed to execute '" + std::string(method) + "': parameter "
            + std::to_string(index + 1) + " is not of type 'Node'");
    return &wrapper->node();
}

namespace {

// A node, or null/undefined.
std::optional<dom::Node*> node_or_null_argument(Realm::Internals& in, Args args, std::size_t index, std::string_view method)
{
    js::Value const value = js::argument(args, index);
    if (value.is_nullish())
        return nullptr;
    return node_argument(in, args, index, method);
}

// The (Node or DOMString)... arguments of the ParentNode and ChildNode
// methods, strings becoming Text nodes, gathered into one fragment.
std::optional<dom::Node*> nodes_argument(Realm::Internals& in, dom::Document& document, Args args)
{
    if (args.size() == 1) {
        if (NodeWrapper* wrapper = in.wrapper_of(args[0]))
            return &wrapper->node();
    }
    dom::DocumentFragment* fragment = document.create<dom::DocumentFragment>();
    for (js::Value const& value : args) {
        if (NodeWrapper* wrapper = in.wrapper_of(value)) {
            if (wrapper->node().parent())
                in.frames_removed(wrapper->node());
            in.adopt_into(document, wrapper->node());
            fragment->append_child(wrapper->node());
            continue;
        }
        std::optional<std::string> text = in.to_utf8(value);
        if (!text)
            return std::nullopt;
        dom::Text* node = document.create<dom::Text>();
        node->data = std::move(*text);
        fragment->append_child(*node);
    }
    return fragment;
}

std::optional<std::string> string_argument(Realm::Internals& in, Args args, std::size_t index)
{
    return in.to_utf8(js::argument(args, index));
}

// A valid attribute local name (DOM §1.4): at least one code unit, and none
// of them ASCII whitespace, U+0000, "/", ">" or "=".
bool is_valid_attribute_name(std::string_view name)
{
    if (name.empty())
        return false;
    for (char const c : name) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == '/' || c == '>' || c == '=' || c == '\0')
            return false;
    }
    return true;
}

// A valid namespace prefix and a valid attribute local name (DOM §1.4): at
// least one code unit, and none of them ASCII whitespace, U+0000, "/" or ">",
// nor "=" in a local name.
bool is_valid_name_part(std::string_view part, bool local_name)
{
    if (part.empty())
        return false;
    for (char const c : part) {
        if (c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ' || c == '\0' || c == '/' || c == '>' || (local_name && c == '='))
            return false;
    }
    return true;
}

// A valid element local name (DOM §1.4): one that starts with an ASCII letter
// may hold anything but ASCII whitespace, U+0000, "/" and ">"; any other
// starts with ":", "_" or a non-ASCII code point and goes on in letters,
// digits, "-", ".", ":", "_" and non-ASCII code points.
bool is_valid_element_local_name(std::string_view name)
{
    if (name.empty())
        return false;
    auto const ascii_alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    auto const non_ascii = [](char c) { return static_cast<unsigned char>(c) >= 0x80; };
    if (ascii_alpha(name[0]))
        return is_valid_name_part(name, false);
    if (name[0] != ':' && name[0] != '_' && !non_ascii(name[0]))
        return false;
    for (char const c : name.substr(1)) {
        if (!ascii_alpha(c) && !(c >= '0' && c <= '9') && c != '-' && c != '.' && c != ':' && c != '_' && !non_ascii(c))
            return false;
    }
    return true;
}

} // namespace

ExtractedName validate_and_extract(std::string namespace_uri, std::string const& qualified_name, bool element)
{
    ExtractedName out { std::move(namespace_uri), "", qualified_name, "" };
    std::size_t const colon = qualified_name.find(':');
    if (colon != std::string::npos) {
        out.prefix = qualified_name.substr(0, colon);
        out.local_name = qualified_name.substr(colon + 1);
        if (!is_valid_name_part(out.prefix, false)) {
            out.error = "InvalidCharacterError";
            return out;
        }
    }
    bool const xmlns_name = qualified_name == "xmlns" || out.prefix == "xmlns";
    if (!(element ? is_valid_element_local_name(out.local_name) : is_valid_name_part(out.local_name, true)))
        out.error = "InvalidCharacterError";
    else if (!out.prefix.empty() && out.namespace_uri.empty())
        out.error = "NamespaceError";
    else if (out.prefix == "xml" && out.namespace_uri != dom::ns::xml)
        out.error = "NamespaceError";
    // The name or prefix xmlns belongs to the XMLNS namespace, and that
    // namespace to nothing else.
    else if (xmlns_name != (out.namespace_uri == dom::ns::xmlns))
        out.error = "NamespaceError";
    return out;
}

namespace {

// "Locate a namespace" for an element: the namespace a prefix ("" for the
// default one) stands for there, "" for none.
std::string located_namespace(dom::Element const& from, std::string_view prefix)
{
    if (prefix == "xml")
        return std::string(dom::ns::xml);
    if (prefix == "xmlns")
        return std::string(dom::ns::xmlns);
    for (dom::Node const* node = &from; node != nullptr && node->is_element(); node = node->parent()) {
        auto const& element = static_cast<dom::Element const&>(*node);
        if (!element.namespace_uri().empty() && element.prefix() == prefix)
            return element.namespace_uri();
        for (dom::Attr const& attribute : element.attributes()) {
            if (attribute.namespace_uri != dom::ns::xmlns)
                continue;
            if (attribute.prefix == "xmlns" ? !prefix.empty() && attribute.local_name == prefix
                                            : prefix.empty() && attribute.prefix.empty() && attribute.local_name == "xmlns")
                return attribute.value;
        }
    }
    return {};
}

// "Locate a namespace prefix" for an element, "" for none.
std::string located_prefix(dom::Element const& from, std::string_view namespace_uri)
{
    for (dom::Node const* node = &from; node != nullptr && node->is_element(); node = node->parent()) {
        auto const& element = static_cast<dom::Element const&>(*node);
        if (element.namespace_uri() == namespace_uri && !element.prefix().empty())
            return element.prefix();
        for (dom::Attr const& attribute : element.attributes()) {
            if (attribute.prefix == "xmlns" && attribute.value == namespace_uri)
                return attribute.local_name;
        }
    }
    return {};
}

dom::Element const* namespace_element(dom::Node& node)
{
    if (node.is_element())
        return static_cast<dom::Element const*>(&node);
    if (node.type() == dom::NodeType::Document)
        return document_element(static_cast<dom::Document&>(node));
    dom::Node const* const parent = node.parent();
    return parent != nullptr && parent->is_element() ? static_cast<dom::Element const*>(parent) : nullptr;
}

}

Native answer_namespace(Realm::Internals& in, dom::Element const* element, NamespaceQuestion question, Args args)
{
    js::Value const given = js::argument(args, 0);
    std::optional<std::string> const text = given.is_nullish() ? std::optional<std::string>("") : in.to_utf8(given);
    if (!text)
        return std::nullopt;
    if (question == NamespaceQuestion::IsDefault)
        return js::Value::boolean((element ? located_namespace(*element, "") : std::string()) == *text);
    std::string found;
    if (element != nullptr && question == NamespaceQuestion::Uri)
        found = located_namespace(*element, *text);
    else if (element != nullptr && !text->empty())
        found = located_prefix(*element, *text);
    return found.empty() ? js::Value::null() : in.string(found);
}

namespace {

// A namespace argument: null and the empty string are no namespace, "".
std::optional<std::string> namespace_argument(Realm::Internals& in, Args args, std::size_t index)
{
    js::Value const value = js::argument(args, index);
    return value.is_nullish() ? std::optional<std::string>("") : in.to_utf8(value);
}

// The insertAdjacent* positions (§4.9 "insert adjacent").
std::optional<std::pair<dom::Node*, dom::Node*>> adjacent_position(Realm::Internals& in, dom::Element& element,
    std::string_view where, std::string_view method)
{
    std::string const position = ascii_lower(where);
    if (position == "beforebegin") {
        if (!element.parent())
            return std::pair<dom::Node*, dom::Node*> { nullptr, nullptr };
        return std::pair<dom::Node*, dom::Node*> { element.parent(), &element };
    }
    if (position == "afterbegin")
        return std::pair<dom::Node*, dom::Node*> { &element, element.children().empty() ? nullptr : element.children().front() };
    if (position == "beforeend")
        return std::pair<dom::Node*, dom::Node*> { &element, nullptr };
    if (position == "afterend") {
        if (!element.parent())
            return std::pair<dom::Node*, dom::Node*> { nullptr, nullptr };
        return std::pair<dom::Node*, dom::Node*> { element.parent(), next_sibling_of(element) };
    }
    in.throw_dom_exception("SyntaxError", "Failed to execute '" + std::string(method) + "': The value provided ('"
        + std::string(where) + "') is not one of 'beforeBegin', 'afterBegin', 'beforeEnd', or 'afterEnd'.");
    return std::nullopt;
}

} // namespace

bool is_character_data(dom::Node const& node)
{
    return node.is_text() || node.type() == dom::NodeType::Comment || node.type() == dom::NodeType::ProcessingInstruction;
}

std::string const& character_data(dom::Node const& node)
{
    if (node.is_text())
        return static_cast<dom::Text const&>(node).data;
    if (node.type() == dom::NodeType::ProcessingInstruction)
        return static_cast<dom::ProcessingInstruction const&>(node).data;
    return static_cast<dom::Comment const&>(node).data;
}

std::u16string data_units(dom::Node const& node)
{
    return js::utf16_from_utf8(character_data(node));
}

void replace_data(Realm::Internals& in, dom::Node& node, std::size_t offset, std::size_t count, std::u16string_view data)
{
    std::u16string units = data_units(node);
    std::optional<std::string> const before
        = in.agent.mutation_observers.empty() ? std::nullopt : std::optional<std::string>(js::utf8_from_utf16(units));
    count = std::min(count, units.size() - offset);
    units.replace(offset, count, data);
    std::string utf8 = js::utf8_from_utf16(units);
    if (node.is_text()) {
        static_cast<dom::Text&>(node).data = std::move(utf8);
        node.mark_style_data();
    } else if (node.type() == dom::NodeType::ProcessingInstruction)
        static_cast<dom::ProcessingInstruction&>(node).data = std::move(utf8);
    else
        static_cast<dom::Comment&>(node).data = std::move(utf8);
    dom::ranges_data_replaced(node, static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(count), static_cast<std::uint32_t>(data.size()));
    mutation_character_data_changed(in, node, before);
    node.document().note_data_change();
    in.realm.note_mutation();
}

void set_data(Realm::Internals& in, dom::Node& node, std::u16string_view units)
{
    replace_data(in, node, 0, data_units(node).size(), units);
}

dom::Text* split_text(Realm::Internals& in, dom::Text& node, std::size_t offset)
{
    std::u16string const units = data_units(node);
    dom::Text* rest = node.document().create<dom::Text>();
    rest->cdata_section = node.cdata_section;
    rest->data = js::utf8_from_utf16(std::u16string_view(units).substr(offset));
    if (dom::Node* parent = node.parent()) {
        parent->insert_before(*rest, next_sibling_of(node));
        dom::ranges_text_split(node, static_cast<std::uint32_t>(offset), *rest);
    }
    replace_data(in, node, offset, units.size() - offset, u"");
    return rest;
}

namespace {

// --- Node ----------------------------------------------------------------------------------

void install_node(Realm::Internals& in, js::Object& node)
{
    js::Interpreter& interpreter = in.interpreter;
    node_getter(in, node, "nodeType", [](Realm::Internals&, dom::Node& n) -> Native {
        switch (n.type()) {
        case dom::NodeType::Element: return js::Value::number(1);
        case dom::NodeType::Text: return js::Value::number(static_cast<dom::Text&>(n).cdata_section ? 4 : 3);
        case dom::NodeType::ProcessingInstruction: return js::Value::number(7);
        case dom::NodeType::Comment: return js::Value::number(8);
        case dom::NodeType::Document: return js::Value::number(9);
        case dom::NodeType::DocumentType: return js::Value::number(10);
        case dom::NodeType::DocumentFragment: return js::Value::number(11);
        }
        return js::Value::number(0);
    });
    node_getter(in, node, "nodeName", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.string(node_name_of(n)); });
    node_accessor(
        in, node, "nodeValue",
        [](Realm::Internals& internals, dom::Node& n) -> Native {
            if (is_character_data(n))
                return internals.string(character_data(n));
            return js::Value::null();
        },
        [](Realm::Internals& internals, dom::Node& n, js::Value const& value) -> Native {
            if (!is_character_data(n))
                return js::Value::undefined();
            std::optional<std::string> text = value.is_nullish() ? std::optional<std::string>("") : internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            set_data(internals, n, js::utf16_from_utf8(*text));
            return js::Value::undefined();
        });
    node_accessor(
        in, node, "textContent",
        [](Realm::Internals& internals, dom::Node& n) -> Native {
            switch (n.type()) {
            case dom::NodeType::Document:
            case dom::NodeType::DocumentType:
                return js::Value::null();
            case dom::NodeType::Text:
            case dom::NodeType::Comment:
            case dom::NodeType::ProcessingInstruction:
                return internals.string(character_data(n));
            case dom::NodeType::Element:
            case dom::NodeType::DocumentFragment:
                break;
            }
            return internals.string(html::text_content(n));
        },
        [](Realm::Internals& internals, dom::Node& n, js::Value const& value) -> Native {
            std::optional<std::string> text = value.is_nullish() ? std::optional<std::string>("") : internals.to_utf8(value);
            if (!text)
                return std::nullopt;
            switch (n.type()) {
            case dom::NodeType::Text:
            case dom::NodeType::Comment:
            case dom::NodeType::ProcessingInstruction:
                set_data(internals, n, js::utf16_from_utf8(*text));
                break;
            case dom::NodeType::Element:
                replace_children_with_text(internals, n, *text);
                break;
            case dom::NodeType::DocumentFragment:
                replace_children_with_text(internals, n, *text);
                break;
            case dom::NodeType::Document:
            case dom::NodeType::DocumentType:
                break;
            }
            return js::Value::undefined();
        });
    node_getter(in, node, "parentNode", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(n.parent()); });
    node_getter(in, node, "parentElement", [](Realm::Internals& internals, dom::Node& n) -> Native {
        dom::Node* parent = n.parent();
        return internals.realm.wrap_or_null(parent && parent->is_element() ? parent : nullptr);
    });
    // childNodes and children are live, and the same object each time.
    node_getter(in, node, "childNodes", [](Realm::Internals& internals, dom::Node& n) -> Native {
        return same_live_collection(
            internals, n, "childNodes", "NodeList",
            [](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                // A template's own children, not its contents' (DOM §4.2.6).
                dom::Node& container = root;
                out = container.children();
            },
            false, Naming::None);
    });
    node_getter(in, node, "firstChild", [](Realm::Internals& internals, dom::Node& n) -> Native {
        return internals.realm.wrap_or_null(n.children().empty() ? nullptr : n.children().front());
    });
    node_getter(in, node, "lastChild", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(n.last_child()); });
    node_getter(in, node, "previousSibling", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(n.previous_sibling()); });
    node_getter(in, node, "nextSibling", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(next_sibling_of(n)); });
    node_getter(in, node, "ownerDocument", [](Realm::Internals& internals, dom::Node& n) -> Native {
        if (n.type() == dom::NodeType::Document)
            return js::Value::null();
        return js::Value::object(internals.wrap(n.document()));
    });
    node_getter(in, node, "isConnected", [](Realm::Internals&, dom::Node& n) -> Native {
        return js::Value::boolean(n.is_connected());
    });
    node_getter(in, node, "baseURI", [](Realm::Internals& internals, dom::Node& n) -> Native {
        // A document read from somewhere has a base of its own.
        if (std::string const& own = n.document().url; &n.document() != internals.document && !own.empty()) {
            if (std::optional<net::Url> const url = net::parse_url(own))
                return internals.string(html::document_base_url(n.document(), *url).serialize());
        }
        return internals.string(internals.base_url().serialize());
    });
    node_method(in, node, "hasChildNodes", 0, [](Realm::Internals&, dom::Node& n, Args) -> Native { return js::Value::boolean(!n.children().empty()); });
    node_method(in, node, "appendChild", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const child = node_argument(internals, args, 0, "appendChild");
        if (!child)
            return std::nullopt;
        return pre_insert(internals, n, **child, nullptr);
    });
    node_method(in, node, "insertBefore", 2, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const child = node_argument(internals, args, 0, "insertBefore");
        if (!child)
            return std::nullopt;
        std::optional<dom::Node*> const reference = node_or_null_argument(internals, args, 1, "insertBefore");
        if (!reference)
            return std::nullopt;
        return pre_insert(internals, n, **child, *reference);
    });
    node_method(in, node, "removeChild", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const child = node_argument(internals, args, 0, "removeChild");
        if (!child)
            return std::nullopt;
        if ((*child)->parent() != &n)
            return internals.throw_dom_exception("NotFoundError", "The node to be removed is not a child of this node");
        js::Value const result = js::Value::object(internals.wrap(**child));
        remove_node(internals, **child);
        return result;
    });
    node_method(in, node, "replaceChild", 2, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const replacement = node_argument(internals, args, 0, "replaceChild");
        std::optional<dom::Node*> const child = node_argument(internals, args, 1, "replaceChild");
        if (!replacement || !child)
            return std::nullopt;
        // Everything is checked before the child is removed (DOM §4.2.3
        // "replace").
        if (!ensure_pre_insertion_validity(internals, n, **replacement, *child, true))
            return std::nullopt;
        js::Interpreter::Roots const roots(internals.interpreter);
        js::Value const result = internals.interpreter.root(js::Value::object(internals.wrap(**child)));
        dom::Node* const reference = next_sibling_of(**child) == *replacement ? next_sibling_of(**replacement) : next_sibling_of(**child);
        remove_node(internals, **child);
        if (!pre_insert(internals, n, **replacement, reference))
            return std::nullopt;
        return result;
    });
    node_method(in, node, "cloneNode", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        if (n.is_shadow_root())
            return internals.throw_dom_exception("NotSupportedError", "Failed to execute 'cloneNode' on 'Node': ShadowRoot nodes are not clonable.");
        dom::Node* clone = clone_node(internals, n, js::Interpreter::to_boolean(js::argument(args, 0)));
        custom_elements_cloned(internals, *clone);
        return js::Value::object(internals.wrap(*clone));
    });
    node_method(in, node, "contains", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const other = node_or_null_argument(internals, args, 0, "contains");
        if (!other)
            return std::nullopt;
        return js::Value::boolean(*other && is_inclusive_ancestor(n, **other));
    });
    node_method(in, node, "isSameNode", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        return js::Value::boolean(internals.realm.node_of(js::argument(args, 0)) == &n);
    });
    node_method(in, node, "isEqualNode", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        dom::Node* other = internals.realm.node_of(js::argument(args, 0));
        if (!other)
            return js::Value::boolean(false);
        return js::Value::boolean(other->type() == n.type() && node_name_of(*other) == node_name_of(n)
            && html::serialize_node(*other) == html::serialize_node(n));
    });
    node_method(in, node, "compareDocumentPosition", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const other = node_argument(internals, args, 0, "compareDocumentPosition");
        if (!other)
            return std::nullopt;
        dom::Node& o = **other;
        if (&o == &n)
            return js::Value::number(0);
        // Disconnected and implementation-specific, and preceding or following
        // by the roots' addresses, so the answer for a pair of trees is the
        // same for all their nodes and the other way round from the other one.
        if (&o.root() != &n.root())
            return js::Value::number(1 | 32 | (std::less<dom::Node const*> {}(&o.root(), &n.root()) ? 2 : 4));
        if (is_inclusive_ancestor(o, n))
            return js::Value::number(8 | 2); // contains, preceding
        if (is_inclusive_ancestor(n, o))
            return js::Value::number(16 | 4); // contained by, following
        return js::Value::number(precedes_in_tree_order(o, n) ? 2 : 4);
    });
    node_method(in, node, "normalize", 0, [](Realm::Internals& internals, dom::Node& n, Args) -> Native {
        // Only exclusive Text nodes are folded: a CDATA section stays (DOM
        // §4.4). An empty one goes; any other takes in the data of those
        // after it, and the live ranges in them.
        auto const exclusive_text = [](dom::Node const& candidate) {
            return candidate.is_text() && !static_cast<dom::Text const&>(candidate).cdata_section;
        };
        std::vector<dom::Node*> descendants;
        collect_descendants(n, descendants);
        for (dom::Node* node_ptr : descendants) {
            if (!exclusive_text(*node_ptr) || !node_ptr->parent())
                continue;
            auto& text = static_cast<dom::Text&>(*node_ptr);
            std::size_t length = data_units(text).size();
            if (length == 0) {
                remove_node(internals, text);
                continue;
            }
            std::vector<dom::Node*> following;
            std::u16string folded;
            for (dom::Node* next = next_sibling_of(text); next && exclusive_text(*next); next = next_sibling_of(*next)) {
                following.push_back(next);
                folded += data_units(*next);
            }
            if (following.empty())
                continue;
            replace_data(internals, text, length, 0, folded);
            for (dom::Node* merged : following) {
                dom::ranges_text_merged(text, *merged, static_cast<std::uint32_t>(length));
                length += data_units(*merged).size();
            }
            for (dom::Node* merged : following)
                remove_node(internals, *merged);
        }
        internals.realm.note_mutation();
        return js::Value::undefined();
    });
    node_method(in, node, "lookupNamespaceURI", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        return answer_namespace(internals, namespace_element(n), NamespaceQuestion::Uri, args);
    });
    node_method(in, node, "lookupPrefix", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        return answer_namespace(internals, namespace_element(n), NamespaceQuestion::Prefix, args);
    });
    node_method(in, node, "isDefaultNamespace", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        return answer_namespace(internals, namespace_element(n), NamespaceQuestion::IsDefault, args);
    });
    for (auto const& [name, value] : { std::pair { "ELEMENT_NODE", 1 }, std::pair { "ATTRIBUTE_NODE", 2 }, std::pair { "TEXT_NODE", 3 },
             std::pair { "CDATA_SECTION_NODE", 4 }, std::pair { "ENTITY_REFERENCE_NODE", 5 }, std::pair { "ENTITY_NODE", 6 },
             std::pair { "PROCESSING_INSTRUCTION_NODE", 7 }, std::pair { "COMMENT_NODE", 8 }, std::pair { "DOCUMENT_NODE", 9 },
             std::pair { "DOCUMENT_TYPE_NODE", 10 }, std::pair { "DOCUMENT_FRAGMENT_NODE", 11 }, std::pair { "NOTATION_NODE", 12 },
             std::pair { "DOCUMENT_POSITION_DISCONNECTED", 1 }, std::pair { "DOCUMENT_POSITION_PRECEDING", 2 },
             std::pair { "DOCUMENT_POSITION_FOLLOWING", 4 }, std::pair { "DOCUMENT_POSITION_CONTAINS", 8 },
             std::pair { "DOCUMENT_POSITION_CONTAINED_BY", 16 }, std::pair { "DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC", 32 } }) {
        node.put(interpreter.key(name), js::Value::number(value), js::Enumerable);
        std::optional<js::Value> const constructor = node.get(interpreter, interpreter.key("constructor"), js::Value::object(&node));
        if (constructor && constructor->is_object())
            constructor->as_object()->put(interpreter.key(name), js::Value::number(value), js::Enumerable);
    }
}

// --- ParentNode and ChildNode mixins --------------------------------------------------------

} // namespace

// ParentNode (DOM §4.2.6) on a prototype; the collections by tag and class
// name are Element's and Document's, not a fragment's.
void install_parent_node(Realm::Internals& in, js::Object& proto, bool with_collections_by_name)
{
    node_getter(in, proto, "children", [](Realm::Internals& internals, dom::Node& n) -> Native {
        return same_live_collection(
            internals, n, "children", "HTMLCollection",
            [](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                // A template's own children, not its contents' (DOM §4.2.6).
                dom::Node& container = root;
                out = element_children(container);
            },
            false, Naming::Elements);
    });
    node_getter(in, proto, "childElementCount", [](Realm::Internals&, dom::Node& n) -> Native {
        return js::Value::number(static_cast<double>(element_children(n).size()));
    });
    node_getter(in, proto, "firstElementChild", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(first_element_child(n)); });
    node_getter(in, proto, "lastElementChild", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(last_element_child(n)); });
    node_method(in, proto, "append", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const nodes = nodes_argument(internals, n.document(), args);
        if (!nodes)
            return std::nullopt;
        if (!pre_insert(internals, n, **nodes, nullptr))
            return std::nullopt;
        return js::Value::undefined();
    });
    node_method(in, proto, "prepend", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const nodes = nodes_argument(internals, n.document(), args);
        if (!nodes)
            return std::nullopt;
        if (!pre_insert(internals, n, **nodes, n.children().empty() ? nullptr : n.children().front()))
            return std::nullopt;
        return js::Value::undefined();
    });
    node_method(in, proto, "replaceChildren", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<dom::Node*> const nodes = nodes_argument(internals, n.document(), args);
        if (!nodes)
            return std::nullopt;
        std::vector<dom::Node*> const old = n.children();
        for (dom::Node* child : old) {
            internals.frames_removed(*child);
            child->remove();
        }
        if (!pre_insert(internals, n, **nodes, nullptr))
            return std::nullopt;
        return js::Value::undefined();
    });
    node_method(in, proto, "querySelector", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<std::string> const text = string_argument(internals, args, 0);
        if (!text)
            return std::nullopt;
        std::optional<css::SelectorList> const list = parse_selector(internals, *text);
        if (!list)
            return std::nullopt;
        std::vector<dom::Node*> const found = query_all(n, *list, true);
        return internals.realm.wrap_or_null(found.empty() ? nullptr : found.front());
    });
    node_method(in, proto, "querySelectorAll", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<std::string> const text = string_argument(internals, args, 0);
        if (!text)
            return std::nullopt;
        std::optional<css::SelectorList> const list = parse_selector(internals, *text);
        if (!list)
            return std::nullopt;
        return node_list(internals, query_all(n, *list, false));
    });
    if (!with_collections_by_name)
        return;
    // The live element collections (DOM §4.2.6): the descendants an element
    // or a document holds of a qualified name, of a namespace and local
    // name, or with every one of a set of classes.
    node_method(in, proto, "getElementsByTagName", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, 0);
        if (!name)
            return std::nullopt;
        return live_collection(
            internals, n, "HTMLCollection",
            [name = *name, lower = ascii_lower(*name)](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                std::vector<dom::Node*> descendants;
                collect_descendants(root, descendants);
                for (dom::Node* d : descendants) {
                    if (!d->is_element())
                        continue;
                    auto const& element = static_cast<dom::Element const&>(*d);
                    // DOM §4.2.6.2: by the qualified name, lowercased for an
                    // HTML element of an HTML document.
                    std::string const& wanted = element.is_html() && !element.document().xml ? lower : name;
                    if (name == "*" || (element.prefix().empty() ? element.local_name() == wanted : element.qualified_name() == wanted))
                        out.push_back(d);
                }
            },
            false, Naming::Elements);
    });
    node_method(in, proto, "getElementsByTagNameNS", 2, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        js::Value const given = js::argument(args, 0);
        std::optional<std::string> const space = given.is_nullish() ? std::optional<std::string>("") : internals.to_utf8(given);
        if (!space)
            return std::nullopt;
        std::optional<std::string> const name = string_argument(internals, args, 1);
        if (!name)
            return std::nullopt;
        return live_collection(
            internals, n, "HTMLCollection",
            [space = *space, name = *name](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                std::vector<dom::Node*> descendants;
                collect_descendants(root, descendants);
                for (dom::Node* d : descendants) {
                    if (!d->is_element())
                        continue;
                    auto const& element = static_cast<dom::Element const&>(*d);
                    if ((space == "*" || element.namespace_uri() == space) && (name == "*" || element.local_name() == name))
                        out.push_back(d);
                }
            },
            false, Naming::Elements);
    });
    node_method(in, proto, "getElementsByClassName", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<std::string> const names = string_argument(internals, args, 0);
        if (!names)
            return std::nullopt;
        return live_collection(
            internals, n, "HTMLCollection",
            [wanted = split_tokens(*names)](Realm::Internals&, dom::Node& root, std::vector<dom::Node*>& out) {
                if (wanted.empty())
                    return;
                std::vector<dom::Node*> descendants;
                collect_descendants(root, descendants);
                for (dom::Node* d : descendants) {
                    if (!d->is_element())
                        continue;
                    dom::Attr const* const attribute = static_cast<dom::Element&>(*d).find_attribute("class");
                    if (attribute == nullptr)
                        continue;
                    std::vector<std::string> const classes = split_tokens(attribute->value);
                    bool const all = std::all_of(wanted.begin(), wanted.end(), [&](std::string const& w) {
                        return std::find(classes.begin(), classes.end(), w) != classes.end();
                    });
                    if (all)
                        out.push_back(d);
                }
            },
            true, Naming::Elements);
    });
}

namespace {

void install_child_node(Realm::Internals& in, js::Object& proto)
{
    node_method(in, proto, "remove", 0, [](Realm::Internals& internals, dom::Node& n, Args) -> Native {
        remove_node(internals, n);
        return js::Value::undefined();
    });
    node_method(in, proto, "before", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        dom::Node* parent = n.parent();
        if (!parent)
            return js::Value::undefined();
        std::optional<dom::Node*> const nodes = nodes_argument(internals, n.document(), args);
        if (!nodes)
            return std::nullopt;
        // The reference is the first preceding sibling not among the nodes.
        dom::Node* reference = &n;
        if (!pre_insert(internals, *parent, **nodes, reference))
            return std::nullopt;
        return js::Value::undefined();
    });
    node_method(in, proto, "after", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        dom::Node* parent = n.parent();
        if (!parent)
            return js::Value::undefined();
        std::optional<dom::Node*> const nodes = nodes_argument(internals, n.document(), args);
        if (!nodes)
            return std::nullopt;
        if (!pre_insert(internals, *parent, **nodes, next_sibling_of(n)))
            return std::nullopt;
        return js::Value::undefined();
    });
    node_method(in, proto, "replaceWith", 0, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        dom::Node* parent = n.parent();
        if (!parent)
            return js::Value::undefined();
        std::optional<dom::Node*> const nodes = nodes_argument(internals, n.document(), args);
        if (!nodes)
            return std::nullopt;
        dom::Node* reference = next_sibling_of(n);
        remove_node(internals, n);
        if (!pre_insert(internals, *parent, **nodes, reference))
            return std::nullopt;
        return js::Value::undefined();
    });
}

// --- Element ----------------------------------------------------------------------------------

void install_element(Realm::Internals& in, js::Object& element)
{
    install_parent_node(in, element, true);
    install_child_node(in, element);
    element_getter(in, element, "tagName", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(tag_name_of(e)); });
    element_getter(in, element, "localName", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(e.local_name()); });
    element_getter(in, element, "namespaceURI", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return e.namespace_uri().empty() ? js::Value::null() : internals.string(e.namespace_uri());
    });
    element_getter(in, element, "prefix", [](Realm::Internals& internals, dom::Element& e) -> Native {
        return e.prefix().empty() ? js::Value::null() : internals.string(e.prefix());
    });
    reflect_string(in, element, "id", "id");
    reflect_string(in, element, "className", "class");
    reflect_string(in, element, "slot", "slot");
    element_forwarding_getter(
        in, element, "classList", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_token_list(internals, e, "class"); },
        "value");
    element_forwarding_getter(
        in, element, "part", [](Realm::Internals& internals, dom::Element& e) -> Native { return make_token_list(internals, e, "part"); }, "value");
    element_getter(in, element, "attributes", [](Realm::Internals& internals, dom::Element& e) -> Native { return attributes_of(internals, e); });
    element_method(in, element, "hasAttributes", 0, [](Realm::Internals&, dom::Element& e, Args) -> Native { return js::Value::boolean(!std::as_const(e).attributes().empty()); });
    element_method(in, element, "getAttributeNames", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        js::Interpreter::Roots const roots(internals.interpreter);
        js::ArrayObject* names = internals.interpreter.new_array();
        internals.interpreter.root(js::Value::object(names));
        for (dom::Attr const& attribute : std::as_const(e).attributes())
            names->push(internals.string(attribute.qualified_name()));
        return js::Value::object(names);
    });
    // The attribute methods (DOM §4.9): those without NS take a qualified
    // name, the first attribute with it in any namespace; the NS forms a
    // namespace and a local name.
    element_method(in, element, "getAttribute", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, 0);
        if (!name)
            return std::nullopt;
        dom::Attr const* attribute = e.find_attribute(e.is_html() ? ascii_lower(*name) : *name);
        return attribute ? internals.string(attribute->value) : js::Value::null();
    });
    element_method(in, element, "getAttributeNS", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const namespace_uri = namespace_argument(internals, args, 0);
        if (!namespace_uri)
            return std::nullopt;
        std::optional<std::string> const name = string_argument(internals, args, 1);
        if (!name)
            return std::nullopt;
        for (dom::Attr const& attribute : std::as_const(e).attributes()) {
            if (attribute.namespace_uri == *namespace_uri && attribute.local_name == *name)
                return internals.string(attribute.value);
        }
        return js::Value::null();
    });
    auto const set_attribute_native = [](Realm::Internals& internals, dom::Element& e, Args args, std::size_t name_index) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, name_index);
        if (!name)
            return std::nullopt;
        // The value converted as its IDL type says: a trusted value is
        // kept, anything else is its string.
        js::Value const given = js::argument(args, name_index + 1);
        js::Interpreter::Roots const roots(internals.interpreter);
        js::Value value = given;
        if (!is_trusted_value(given)) {
            std::optional<std::string> const text = internals.to_utf8(given);
            if (!text)
                return std::nullopt;
            value = internals.interpreter.root(internals.string(*text));
        }
        if (!is_valid_attribute_name(*name))
            return internals.throw_dom_exception("InvalidCharacterError", "'" + *name + "' is not a valid attribute name");
        std::string const lower = e.is_html() ? ascii_lower(*name) : *name;
        std::optional<std::string> verified = trusted_attribute_value(internals, e, "", lower, value);
        if (!verified)
            return std::nullopt;
        set_attribute(internals, e, lower, std::move(*verified));
        return js::Value::undefined();
    };
    element_method(in, element, "setAttribute", 2, [set_attribute_native](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        return set_attribute_native(internals, e, args, 0);
    });
    // The qualified name validated and split, the attribute of that namespace
    // and local name takes the value, or one is appended with the prefix.
    element_method(in, element, "setAttributeNS", 3, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> namespace_uri = namespace_argument(internals, args, 0);
        if (!namespace_uri)
            return std::nullopt;
        std::optional<std::string> const qualified_name = string_argument(internals, args, 1);
        if (!qualified_name)
            return std::nullopt;
        js::Value const given = js::argument(args, 2);
        js::Interpreter::Roots const roots(internals.interpreter);
        js::Value value = given;
        if (!is_trusted_value(given)) {
            std::optional<std::string> const text = internals.to_utf8(given);
            if (!text)
                return std::nullopt;
            value = internals.interpreter.root(internals.string(*text));
        }
        ExtractedName const name = validate_and_extract(std::move(*namespace_uri), *qualified_name);
        if (!name.error.empty())
            return internals.throw_dom_exception(name.error, "'" + *qualified_name + "' is not a valid attribute name in the namespace '" + name.namespace_uri + "'");
        std::optional<std::string> verified = trusted_attribute_value(internals, e, name.namespace_uri, name.local_name, value);
        if (!verified)
            return std::nullopt;
        set_attribute_ns(internals, e, name.namespace_uri, name.prefix, name.local_name, std::move(*verified));
        return js::Value::undefined();
    });
    element_method(in, element, "removeAttribute", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, 0);
        if (!name)
            return std::nullopt;
        remove_attribute(internals, e, e.is_html() ? ascii_lower(*name) : *name);
        return js::Value::undefined();
    });
    element_method(in, element, "removeAttributeNS", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const namespace_uri = namespace_argument(internals, args, 0);
        if (!namespace_uri)
            return std::nullopt;
        std::optional<std::string> const name = string_argument(internals, args, 1);
        if (!name)
            return std::nullopt;
        remove_attribute_ns(internals, e, *namespace_uri, *name);
        return js::Value::undefined();
    });
    element_method(in, element, "hasAttribute", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, 0);
        if (!name)
            return std::nullopt;
        return js::Value::boolean(e.has_attribute(e.is_html() ? ascii_lower(*name) : *name));
    });
    element_method(in, element, "hasAttributeNS", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const namespace_uri = namespace_argument(internals, args, 0);
        if (!namespace_uri)
            return std::nullopt;
        std::optional<std::string> const name = string_argument(internals, args, 1);
        if (!name)
            return std::nullopt;
        for (dom::Attr const& attribute : std::as_const(e).attributes()) {
            if (attribute.namespace_uri == *namespace_uri && attribute.local_name == *name)
                return js::Value::boolean(true);
        }
        return js::Value::boolean(false);
    });
    element_method(in, element, "toggleAttribute", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, 0);
        if (!name)
            return std::nullopt;
        if (!is_valid_attribute_name(*name))
            return internals.throw_dom_exception("InvalidCharacterError", "'" + *name + "' is not a valid attribute name");
        std::string const lower = e.is_html() ? ascii_lower(*name) : *name;
        bool const present = e.has_attribute(lower);
        js::Value const force = js::argument(args, 1);
        bool const want = force.is_undefined() ? !present : js::Interpreter::to_boolean(force);
        if (want && !present)
            set_attribute(internals, e, lower, "");
        else if (!want && present)
            remove_attribute(internals, e, lower);
        return js::Value::boolean(want);
    });
    element_method(in, element, "getAttributeNode", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const name = string_argument(internals, args, 0);
        if (!name)
            return std::nullopt;
        std::string const lower = e.is_html() ? ascii_lower(*name) : *name;
        std::vector<dom::Attr> const& attributes = std::as_const(e).attributes();
        for (std::size_t i = 0; i < attributes.size(); ++i) {
            if (attributes[i].has_qualified_name(lower))
                return attribute_node(internals, e, i);
        }
        return js::Value::null();
    });
    element_method(in, element, "getAttributeNodeNS", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const namespace_uri = namespace_argument(internals, args, 0);
        if (!namespace_uri)
            return std::nullopt;
        std::optional<std::string> const name = string_argument(internals, args, 1);
        if (!name)
            return std::nullopt;
        std::vector<dom::Attr> const& attributes = std::as_const(e).attributes();
        for (std::size_t i = 0; i < attributes.size(); ++i) {
            if (attributes[i].namespace_uri == *namespace_uri && attributes[i].local_name == *name)
                return attribute_node(internals, e, i);
        }
        return js::Value::null();
    });
    // setAttributeNode, setAttributeNodeNS, removeAttributeNode (DOM §4.9):
    // the Attr objects themselves (Attributes.cpp).
    for (std::string_view const method : { "setAttributeNode", "setAttributeNodeNS" }) {
        element_method(in, element, method, 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
            return set_attribute_node(internals, e, js::argument(args, 0));
        });
    }
    element_method(in, element, "removeAttributeNode", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        return remove_attribute_node(internals, e, js::argument(args, 0));
    });
    element_accessor(
        in, element, "innerHTML",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::serialize_children(content_container(e))); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const markup = value.is_null() ? std::optional<std::string>("") : internals.to_utf8(value);
            if (!markup)
                return std::nullopt;
            replace_children_with_markup(internals, content_container(e), e, *markup);
            return js::Value::undefined();
        });
    element_accessor(
        in, element, "outerHTML",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.string(html::serialize_node(e)); },
        [](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
            std::optional<std::string> const markup = value.is_null() ? std::optional<std::string>("") : internals.to_utf8(value);
            if (!markup)
                return std::nullopt;
            dom::Node* parent = e.parent();
            if (!parent)
                return js::Value::undefined();
            if (parent->type() == dom::NodeType::Document)
                return internals.throw_dom_exception("NoModificationAllowedError", "This element has no parent element");
            dom::Element* context = parent->is_element() ? static_cast<dom::Element*>(parent) : body_element(*internals.document);
            if (!context)
                context = internals.document->create<dom::Element>(std::string(dom::ns::html), "body");
            std::vector<dom::Node*> const children = parse_markup(internals, *context, *markup);
            dom::Node* reference = next_sibling_of(e);
            internals.frames_removed(e);
            e.remove();
            for (dom::Node* child : children)
                insert_one(internals, *parent, *child, reference);
            internals.realm.note_mutation();
            return js::Value::undefined();
        });
    element_method(in, element, "insertAdjacentHTML", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const where = string_argument(internals, args, 0);
        std::optional<std::string> const markup = string_argument(internals, args, 1);
        if (!where || !markup)
            return std::nullopt;
        auto const position = adjacent_position(internals, e, *where, "insertAdjacentHTML");
        if (!position)
            return std::nullopt;
        dom::Node* const parent = position->first;
        if (!parent)
            return js::Value::undefined();
        if (parent->type() == dom::NodeType::Document)
            return internals.throw_dom_exception("NoModificationAllowedError", "The element has no parent");
        dom::Element* context = parent->is_element() ? static_cast<dom::Element*>(parent) : &e;
        std::vector<dom::Node*> const children = parse_markup(internals, *context, *markup);
        for (dom::Node* child : children)
            insert_one(internals, *parent, *child, position->second);
        return js::Value::undefined();
    });
    element_method(in, element, "insertAdjacentElement", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const where = string_argument(internals, args, 0);
        if (!where)
            return std::nullopt;
        std::optional<dom::Node*> const node = node_argument(internals, args, 1, "insertAdjacentElement");
        if (!node)
            return std::nullopt;
        auto const position = adjacent_position(internals, e, *where, "insertAdjacentElement");
        if (!position)
            return std::nullopt;
        if (!position->first)
            return js::Value::null();
        return pre_insert(internals, *position->first, **node, position->second);
    });
    element_method(in, element, "insertAdjacentText", 2, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const where = string_argument(internals, args, 0);
        std::optional<std::string> text = string_argument(internals, args, 1);
        if (!where || !text)
            return std::nullopt;
        auto const position = adjacent_position(internals, e, *where, "insertAdjacentText");
        if (!position)
            return std::nullopt;
        if (!position->first)
            return js::Value::undefined();
        dom::Text* node = e.document().create<dom::Text>();
        node->data = std::move(*text);
        if (!pre_insert(internals, *position->first, *node, position->second))
            return std::nullopt;
        return js::Value::undefined();
    });
    element_getter(in, element, "previousElementSibling", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.realm.wrap_or_null(previous_element_sibling(e)); });
    element_getter(in, element, "nextElementSibling", [](Realm::Internals& internals, dom::Element& e) -> Native { return internals.realm.wrap_or_null(next_element_sibling(e)); });
    auto const matches_native = [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const text = string_argument(internals, args, 0);
        if (!text)
            return std::nullopt;
        std::optional<css::SelectorList> const list = parse_selector(internals, *text);
        if (!list)
            return std::nullopt;
        ScopingRoot const scoping(e);
        return js::Value::boolean(css::matches(*list, e));
    };
    element_method(in, element, "matches", 1, matches_native);
    element_method(in, element, "webkitMatchesSelector", 1, matches_native);
    element_method(in, element, "closest", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<std::string> const text = string_argument(internals, args, 0);
        if (!text)
            return std::nullopt;
        std::optional<css::SelectorList> const list = parse_selector(internals, *text);
        if (!list)
            return std::nullopt;
        ScopingRoot const scoping(e);
        for (dom::Node* node = &e; node && node->is_element(); node = node->parent()) {
            if (css::matches(*list, *static_cast<dom::Element*>(node)))
                return js::Value::object(internals.wrap(*node));
        }
        return js::Value::null();
    });
    element_method(in, element, "getBoundingClientRect", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        std::optional<LayoutBox> const box = client_box(internals, e);
        if (!box)
            return make_rect(internals, 0, 0, 0, 0);
        return make_rect(internals, *box);
    });
    element_method(in, element, "getClientRects", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        js::Interpreter::Roots const roots(internals.interpreter);
        js::ArrayObject* rects = internals.interpreter.new_array();
        internals.interpreter.root(js::Value::object(rects));
        // An SVG element that is never rendered, or is inside one, has no
        // box at all.
        if (e.namespace_uri() == dom::ns::svg && svg::outermost_svg(e) != nullptr && svg::outermost_svg(e) != &e && svg::in_never_rendered(e))
            return js::Value::object(rects);
        // One rectangle per fragment of the box (CSSOM View §6.1): a box
        // broken across columns has one per column it reaches.
        if (std::optional<LayoutBox> const box = client_box(internals, e)) {
            if (box->pieces.empty()) {
                rects->push(make_rect(internals, *box));
            } else {
                for (std::array<float, 4> const& piece : box->pieces)
                    rects->push(make_rect(internals, LayoutBox { piece[0], piece[1], piece[2], piece[3] }));
            }
        }
        return js::Value::object(rects);
    });
    element_method(in, element, "checkVisibility", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return js::Value::boolean(internals.hooks.layout_box ? internals.hooks.layout_box(e).has_value() : true);
    });
    // clientWidth and clientHeight (CSSOM View §6): the root element's are
    // the viewport's; any other box's are its padding box's, which is its
    // border box without the borders. clientTop and clientLeft are those
    // borders. The style's lengths are the engine's px; the box is CSS px.
    static constexpr auto client_metric = [](Realm::Internals& internals, dom::Element& e, int which, bool own_box_only = false) -> Native {
        // 0 width, 1 height, 2 top, 3 left.
        // (In quirks mode the body's are the viewport's too.)
        bool const root = e.parent() != nullptr && e.parent()->type() == dom::NodeType::Document;
        bool const quirks_body = !own_box_only && e.document().quirks_mode == dom::QuirksMode::Yes && &e == body_element(e.document());
        if ((root || quirks_body) && which < 2) {
            if (internals.hooks.refresh_viewport)
                internals.hooks.refresh_viewport();
            return js::Value::number(static_cast<double>(which == 0 ? internals.hooks.viewport_width : internals.hooks.viewport_height));
        }
        if (!internals.hooks.layout_box)
            return js::Value::number(0);
        std::optional<LayoutBox> const box = internals.hooks.layout_box(e);
        if (!box)
            return js::Value::number(0);
        css::ComputedStyle const* const style = internals.hooks.computed_style ? internals.hooks.computed_style(e) : nullptr;
        // An inline box has none of the four (CSSOM View §6: "if the CSS
        // layout box is inline, return zero"); a replaced element, a control
        // and a button are boxes of their own whatever their display says.
        if (style && style->display == css::Display::Inline) {
            bool own_box = e.is_svg("svg");
            for (char const* const name : { "img", "iframe", "canvas", "video", "audio", "embed", "object", "input", "textarea", "select",
                     "button", "meter", "progress" })
                own_box = own_box || e.is_html(name);
            if (!own_box)
                return js::Value::number(0);
        }
        float const scale = internals.hooks.device_scale > 0 ? internals.hooks.device_scale : 1.0f;
        float const left = style ? style->border_left.width / scale : 0.0f;
        float const right = style ? style->border_right.width / scale : 0.0f;
        float const top = style ? style->border_top.width / scale : 0.0f;
        float const bottom = style ? style->border_bottom.width / scale : 0.0f;
        switch (which) {
        // (A box broken across columns: its size as one box, before the breaks.)
        case 0: return js::Value::number(std::round(static_cast<double>(std::max(0.0f, (box->whole ? (*box->whole)[0] : box->width) - left - right))));
        case 1: return js::Value::number(std::round(static_cast<double>(std::max(0.0f, (box->whole ? (*box->whole)[1] : box->height) - top - bottom))));
        case 2: return js::Value::number(std::round(static_cast<double>(top)));
        default: return js::Value::number(std::round(static_cast<double>(left)));
        }
    };
    element_getter(in, element, "clientWidth", [](Realm::Internals& internals, dom::Element& e) -> Native { return client_metric(internals, e, 0); });
    element_getter(in, element, "clientHeight", [](Realm::Internals& internals, dom::Element& e) -> Native { return client_metric(internals, e, 1); });
    element_getter(in, element, "clientTop", [](Realm::Internals& internals, dom::Element& e) -> Native { return client_metric(internals, e, 2); });
    element_getter(in, element, "clientLeft", [](Realm::Internals& internals, dom::Element& e) -> Native { return client_metric(internals, e, 3); });
    // scrollWidth and scrollHeight: a box that scrolls reaches as far as its
    // padding box and the range beyond it; any other is its own box. The
    // page's own scroller reaches as far as the page does.
    static constexpr auto page_extent = [](Realm::Internals& internals, dom::Element const& e, bool down) -> std::optional<double> {
        if (!scrolls_the_page(internals, e) || !internals.hooks.snap_container)
            return std::nullopt;
        if (internals.hooks.refresh_viewport)
            internals.hooks.refresh_viewport();
        double reach = static_cast<double>(down ? internals.hooks.viewport_height : internals.hooks.viewport_width);
        if (down) {
            if (std::optional<layout::SnapContainer> const page = internals.hooks.snap_container(*internals.document, nullptr))
                return std::round(static_cast<double>(page->port[1] + page->range[1]));
        }
        std::optional<ElementScroll> const at = internals.hooks.element_scroll ? internals.hooks.element_scroll(e) : std::nullopt;
        std::optional<LayoutBox> const box = internals.hooks.layout_box ? internals.hooks.layout_box(e) : std::nullopt;
        if (at && box)
            reach = std::max(reach, std::round(static_cast<double>(down ? box->y + box->height + at->range_y : box->x + box->width + at->range_x)));
        return reach;
    };
    for (bool const vertical : { false, true }) {
        element_getter(in, element, vertical ? "scrollHeight" : "scrollWidth",
            vertical ? +[](Realm::Internals& internals, dom::Element& e) -> Native {
                if (std::optional<double> const page = page_extent(internals, e, true))
                    return js::Value::number(*page);
                if (internals.hooks.element_scroll) {
                    if (std::optional<ElementScroll> const at = internals.hooks.element_scroll(e)) {
                        std::optional<js::Value> const client = client_metric(internals, e, 1, true);
                        return js::Value::number((client && client->is_number() ? client->as_number() : 0) + std::round(static_cast<double>(at->range_y - at->least_y + at->clipped_y)));
                    }
                }
                if (!internals.hooks.layout_box)
                    return js::Value::number(0);
                std::optional<LayoutBox> const box = internals.hooks.layout_box(e);
                if (box && box->whole)
                    return js::Value::number(std::round(static_cast<double>((*box->whole)[1])));
                return js::Value::number(box ? std::round(static_cast<double>(box->height)) : 0);
            }
                     : +[](Realm::Internals& internals, dom::Element& e) -> Native {
                           if (std::optional<double> const page = page_extent(internals, e, false))
                               return js::Value::number(*page);
                           if (internals.hooks.element_scroll) {
                               if (std::optional<ElementScroll> const at = internals.hooks.element_scroll(e)) {
                                   std::optional<js::Value> const client = client_metric(internals, e, 0, true);
                                   return js::Value::number((client && client->is_number() ? client->as_number() : 0) + std::round(static_cast<double>(at->range_x - at->least_x + at->clipped_x)));
                               }
                           }
                           if (!internals.hooks.layout_box)
                               return js::Value::number(0);
                           std::optional<LayoutBox> const box = internals.hooks.layout_box(e);
                           if (box && box->whole)
                               return js::Value::number(std::round(static_cast<double>((*box->whole)[0])));
                           return js::Value::number(box ? std::round(static_cast<double>(box->width)) : 0);
                       });
    }
    // scrollTop and scrollLeft: where a box that scrolls has its content
    // (the page's, for the scrolling element), written to move it.
    for (bool const vertical : { true, false }) {
        element_accessor(
            in, element, vertical ? "scrollTop" : "scrollLeft",
            vertical ? +[](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::number(element_scroll_of(internals, e).second); }
                     : +[](Realm::Internals& internals, dom::Element& e) -> Native { return js::Value::number(element_scroll_of(internals, e).first); },
            vertical ? +[](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                std::optional<double> const number = internals.interpreter.to_number(value);
                if (!number)
                    return std::nullopt;
                scroll_element_to(internals, e, std::nullopt, *number);
                return js::Value::undefined();
            }
                     : +[](Realm::Internals& internals, dom::Element& e, js::Value const& value) -> Native {
                           std::optional<double> const number = internals.interpreter.to_number(value);
                           if (!number)
                               return std::nullopt;
                           scroll_element_to(internals, e, *number, std::nullopt);
                           return js::Value::undefined();
                       });
    }
    // scrollTo and scroll take a place, scrollBy a distance: (x, y) or a
    // ScrollToOptions, whose side left out stays where it is.
    for (std::string_view const name : { "scrollTo", "scroll", "scrollBy" }) {
        element_method(in, element, name, 0,
            name == "scrollBy" ? +[](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
                std::optional<std::pair<std::optional<double>, std::optional<double>>> const asked = scroll_arguments(internals.interpreter, args);
                if (!asked)
                    return std::nullopt;
                std::optional<ScrollMoves::Behavior> const behavior = scroll_behavior_argument(internals, js::argument(args, 0));
                if (!behavior)
                    return std::nullopt;
                std::pair<double, double> const at = element_scroll_of(internals, e);
                scroll_element_to(internals, e, asked->first ? std::optional(at.first + *asked->first) : std::nullopt,
                    asked->second ? std::optional(at.second + *asked->second) : std::nullopt, *behavior, layout::SnapIntent::Way);
                return js::Value::undefined();
            }
                               : +[](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
                                     std::optional<std::pair<std::optional<double>, std::optional<double>>> const asked = scroll_arguments(internals.interpreter, args);
                                     if (!asked)
                                         return std::nullopt;
                                     std::optional<ScrollMoves::Behavior> const behavior = scroll_behavior_argument(internals, js::argument(args, 0));
                                     if (!behavior)
                                         return std::nullopt;
                                     scroll_element_to(internals, e, asked->first, asked->second, *behavior);
                                     return js::Value::undefined();
                                 });
    }
    // scrollIntoView(alignToTop | ScrollIntoViewOptions), and WebKit's
    // scrollIntoViewIfNeeded(centerIfNeeded), which moves only what must.
    element_method(in, element, "scrollIntoView", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::string block = "start";
        std::string inline_side = "nearest";
        js::Value const given = js::argument(args, 0);
        std::optional<ScrollMoves::Behavior> const behavior = scroll_behavior_argument(internals, given);
        if (!behavior)
            return std::nullopt;
        std::string container = "all";
        if (given.is_boolean()) {
            block = given.as_boolean() ? "start" : "end";
        } else if (given.is_object()) {
            for (auto const& [name, out] : { std::pair { "block", &block }, std::pair { "container", &container }, std::pair { "inline", &inline_side } }) {
                std::optional<js::Value> const value = internals.interpreter.get(given, name);
                if (!value)
                    return std::nullopt;
                if (!value->is_undefined()) {
                    std::optional<std::string> text = internals.to_utf8(*value);
                    if (!text)
                        return std::nullopt;
                    bool const known = out == &container ? *text == "all" || *text == "nearest"
                                                         : *text == "start" || *text == "center" || *text == "end" || *text == "nearest";
                    if (!known)
                        return internals.interpreter.throw_type_error("The provided value '" + *text + "' is not one scrollIntoView takes.");
                    *out = std::move(*text);
                }
            }
        }
        scroll_into_view(internals, e, block, inline_side, *behavior, container == "nearest");
        return js::Value::undefined();
    });
    element_method(in, element, "scrollIntoViewIfNeeded", 0, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        bool const center = args.empty() || js::Interpreter::to_boolean(args[0]);
        scroll_into_view(internals, e, center ? "center-if-needed" : "nearest", center ? "center-if-needed" : "nearest", ScrollMoves::Behavior::Auto, false);
        return js::Value::undefined();
    });
    element_method(in, element, "requestPointerLock", 0, [](Realm::Internals&, dom::Element&, Args) -> Native { return js::Value::undefined(); });
    // Pointer capture (Pointer Events §10): the one pointer there is, the
    // mouse, has id 1 and is always active.
    element_method(in, element, "setPointerCapture", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const id = internals.interpreter.to_number(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        if (*id != 1)
            return internals.throw_dom_exception("NotFoundError", "No active pointer with the given id is found.");
        if (!e.is_connected())
            return internals.throw_dom_exception("InvalidStateError", "The element is not in a document.");
        if (internals.buttons_down != 0)
            internals.pointer_capture_asked = &e;
        return js::Value::undefined();
    });
    element_method(in, element, "releasePointerCapture", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const id = internals.interpreter.to_number(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        if (*id != 1)
            return internals.throw_dom_exception("NotFoundError", "No active pointer with the given id is found.");
        if (internals.pointer_capture_asked == &e)
            internals.pointer_capture_asked = nullptr;
        return js::Value::undefined();
    });
    element_method(in, element, "hasPointerCapture", 1, [](Realm::Internals& internals, dom::Element& e, Args args) -> Native {
        std::optional<double> const id = internals.interpreter.to_number(js::argument(args, 0));
        if (!id)
            return std::nullopt;
        return js::Value::boolean(*id == 1 && internals.pointer_capture_asked == &e);
    });
    // requestFullscreen(): shown over the whole screen when the shell agrees
    // (Fullscreen.cpp).
    element_promise_method(in, element, "requestFullscreen", 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
        return request_fullscreen(internals, e);
    });
    // The prefixed names pages still write (Fullscreen §5, legacy): the
    // same request, its promise not handed back.
    for (std::string_view const name : { "webkitRequestFullscreen", "webkitRequestFullScreen" }) {
        element_method(in, element, name, 0, [](Realm::Internals& internals, dom::Element& e, Args) -> Native {
            Native const promise = request_fullscreen(internals, e);
            if (!promise)
                return std::nullopt;
            if (promise->is_object())
                if (auto* made = dynamic_cast<js::PromiseObject*>(promise->as_object()))
                    made->set_handled();
            return js::Value::undefined();
        });
    }
}

// --- CharacterData, Text, Comment ------------------------------------------------------------

void install_character_data(Realm::Internals& in, js::Object& character_data, js::Object& text)
{
    install_child_node(in, character_data);
    node_accessor(
        in, character_data, "data",
        [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.string(js::utf8_from_utf16(data_units(n))); },
        [](Realm::Internals& internals, dom::Node& n, js::Value const& value) -> Native {
            std::optional<std::string> const data = value.is_null() ? std::optional<std::string>("") : internals.to_utf8(value);
            if (!data)
                return std::nullopt;
            set_data(internals, n, js::utf16_from_utf8(*data));
            return js::Value::undefined();
        });
    node_getter(in, character_data, "length", [](Realm::Internals&, dom::Node& n) -> Native {
        return js::Value::number(static_cast<double>(data_units(n).size()));
    });
    node_getter(in, character_data, "previousElementSibling", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(previous_element_sibling(n)); });
    node_getter(in, character_data, "nextElementSibling", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.realm.wrap_or_null(next_element_sibling(n)); });
    node_method(in, character_data, "substringData", 2, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<double> const offset = internals.interpreter.to_number(js::argument(args, 0));
        std::optional<double> const count = internals.interpreter.to_number(js::argument(args, 1));
        if (!offset || !count)
            return std::nullopt;
        std::u16string const units = data_units(n);
        auto const start = static_cast<std::size_t>(std::max(0.0, *offset));
        if (start > units.size())
            return internals.throw_dom_exception("IndexSizeError", "The offset is larger than the node's length");
        auto const length = static_cast<std::size_t>(std::max(0.0, *count));
        return internals.string(js::utf8_from_utf16(std::u16string_view(units).substr(start, length)));
    });
    node_method(in, character_data, "appendData", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<std::string> const data = string_argument(internals, args, 0);
        if (!data)
            return std::nullopt;
        replace_data(internals, n, data_units(n).size(), 0, js::utf16_from_utf8(*data));
        return js::Value::undefined();
    });
    // The offset and count are WebIDL unsigned longs.
    auto const replace = [](Realm::Internals& internals, dom::Node& n, double offset, double count, std::string_view data) -> Native {
        std::uint32_t const start = to_unsigned_long(offset);
        if (start > data_units(n).size())
            return internals.throw_dom_exception("IndexSizeError", "The offset is larger than the node's length");
        replace_data(internals, n, start, to_unsigned_long(count), js::utf16_from_utf8(data));
        return js::Value::undefined();
    };
    node_method(in, character_data, "insertData", 2, [replace](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<double> const offset = internals.interpreter.to_number(js::argument(args, 0));
        std::optional<std::string> const data = string_argument(internals, args, 1);
        if (!offset || !data)
            return std::nullopt;
        return replace(internals, n, *offset, 0, *data);
    });
    node_method(in, character_data, "deleteData", 2, [replace](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<double> const offset = internals.interpreter.to_number(js::argument(args, 0));
        std::optional<double> const count = internals.interpreter.to_number(js::argument(args, 1));
        if (!offset || !count)
            return std::nullopt;
        return replace(internals, n, *offset, *count, "");
    });
    node_method(in, character_data, "replaceData", 3, [replace](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<double> const offset = internals.interpreter.to_number(js::argument(args, 0));
        std::optional<double> const count = internals.interpreter.to_number(js::argument(args, 1));
        std::optional<std::string> const data = string_argument(internals, args, 2);
        if (!offset || !count || !data)
            return std::nullopt;
        return replace(internals, n, *offset, *count, *data);
    });
    node_getter(in, text, "wholeText", [](Realm::Internals& internals, dom::Node& n) -> Native {
        // This text node with its contiguous text siblings.
        dom::Node* first = &n;
        while (dom::Node* previous = first->previous_sibling()) {
            if (!previous->is_text())
                break;
            first = previous;
        }
        std::string whole;
        for (dom::Node* node = first; node && node->is_text(); node = next_sibling_of(*node))
            whole += static_cast<dom::Text&>(*node).data;
        return internals.string(whole);
    });
    node_method(in, text, "splitText", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<double> const offset = internals.interpreter.to_number(js::argument(args, 0));
        if (!offset)
            return std::nullopt;
        if (!n.is_text())
            return internals.interpreter.throw_type_error("Illegal invocation");
        std::uint32_t const at = to_unsigned_long(*offset);
        if (at > data_units(n).size())
            return internals.throw_dom_exception("IndexSizeError", "The offset is larger than the node's length");
        return js::Value::object(internals.wrap(*split_text(internals, static_cast<dom::Text&>(n), at)));
    });
}

// The attribute SVGURIReference's href reflects: href in no namespace, else
// the href in the XLink namespace SVG 2 keeps for old content, which is
// xlink:href whether the parser or setAttributeNS put it there. An attribute
// in no namespace named xlink:href is neither.
dom::Attr const* reflected_href(dom::Element const& element)
{
    dom::Attr const* xlink = nullptr;
    for (dom::Attr const& attribute : element.attributes()) {
        if (attribute.local_name != "href")
            continue;
        if (attribute.namespace_uri.empty())
            return &attribute;
        if (attribute.namespace_uri == dom::ns::xlink && xlink == nullptr)
            xlink = &attribute;
    }
    return xlink;
}

} // namespace

std::string const* svg_href(dom::Element const& element)
{
    dom::Attr const* const href = reflected_href(element);
    return href ? &href->value : nullptr;
}

void set_svg_href(Realm::Internals& in, dom::Element& element, std::string value)
{
    // The write goes to the attribute reflected — an xlink:href while there
    // is no href, else href, made in no namespace when there is neither.
    dom::Attr const* const reflected = reflected_href(element);
    std::string const namespace_uri = reflected ? reflected->namespace_uri : std::string();
    set_attribute_ns(in, element, namespace_uri, "", "href", std::move(value));
}

// --- install_nodes ---------------------------------------------------------------------------------

void install_nodes(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Object* event_target = in.prototype("EventTarget");

    js::Object* node = define_interface(in, "Node", event_target);
    install_node(in, *node);

    js::Object* element = define_interface(in, "Element", node);
    install_element(in, *element);
    install_aria_mixin(in, *element);
    // Element's own handlers: the Fullscreen API's pair (with the prefixed
    // names pages still write) and the clipboard's before- events. HTML's
    // GlobalEventHandlers belong to the HTML, SVG and MathML element
    // interfaces below, not to Element (HTML §8.1.8.2).
    static constexpr std::string_view element_event_types[] = { "beforecopy", "beforecut", "beforepaste", "fullscreenchange",
        "fullscreenerror", "search", "webkitfullscreenchange", "webkitfullscreenerror" };
    define_event_handlers(in, *element, element_event_types);

    js::Object* html_element = define_interface(in, "HTMLElement", element);
    js::Object* svg_element = define_interface(in, "SVGElement", element);
    define_event_handlers(in, *html_element, global_event_handler_types());
    define_event_handlers(in, *svg_element, global_event_handler_types());
    // An SVG element has an inline style of its own, the same as an HTML
    // one: both include ElementCSSInlineStyle (CSSOM §6.4). Pages that draw
    // their icons in SVG set it constantly, and without it every such line
    // is a failure they never see the cause of.
    element_forwarding_getter(
        in, *svg_element, "style",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return make_style_declaration(internals, &e, false); }, "cssText");
    // The SVG element interfaces under SVGElement are a group of their own,
    // installed when a page first meets one (SvgElements.cpp, install_svg).
    // The nearest svg element above an SVG element, or null for the
    // outermost one (SVG §5.9); the viewport one is the same here, as no
    // symbol, pattern or marker establishes a viewport of its own yet.
    for (std::string_view const name : { "ownerSVGElement", "viewportElement" }) {
        element_getter(in, *svg_element, name, [](Realm::Internals& internals, dom::Element& e) -> Native {
            for (dom::Node* at = e.parent(); at; at = at->parent()) {
                if (at->is_element() && static_cast<dom::Element*>(at)->is_svg("svg"))
                    return js::Value::object(internals.wrap(*at));
            }
            return js::Value::null();
        });
    }
    js::Object* mathml_element = define_interface(in, "MathMLElement", element);
    define_event_handlers(in, *mathml_element, global_event_handler_types());
    define_interface(in, "MathMLAnchorElement", mathml_element);
    install_html_elements(in, *html_element);
    // HTMLOrSVGElement (HTML §3.2.7): dataset, nonce, autofocus, tabIndex,
    // focus and blur are an SVG element's and a MathML element's as they
    // are an HTML element's — members of their own on each prototype; and a
    // MathML element's inline style is as an SVG element's.
    install_html_or_svg_element(in, *svg_element, true);
    install_html_or_svg_element(in, *mathml_element, true);
    element_forwarding_getter(
        in, *mathml_element, "style",
        [](Realm::Internals& internals, dom::Element& e) -> Native { return make_style_declaration(internals, &e, false); }, "cssText");

    js::Object* character_data = define_interface(in, "CharacterData", node);
    js::Object* text = define_interface(in, "Text", character_data,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> data = args.empty() ? std::optional<std::string>("") : internals.to_utf8(args[0]);
            if (!data)
                return std::nullopt;
            dom::Text* node_ptr = internals.document->create<dom::Text>();
            node_ptr->data = std::move(*data);
            return js::Value::object(internals.wrap(*node_ptr));
        });
    js::Object* comment = define_interface(in, "Comment", character_data,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> data = args.empty() ? std::optional<std::string>("") : internals.to_utf8(args[0]);
            if (!data)
                return std::nullopt;
            dom::Comment* node_ptr = internals.document->create<dom::Comment>();
            node_ptr->data = std::move(*data);
            return js::Value::object(internals.wrap(*node_ptr));
        });
    (void)comment;
    install_character_data(in, *character_data, *text);
    // Neither has a constructor: a document makes them.
    define_interface(in, "CDATASection", text);
    js::Object* processing_instruction = define_interface(in, "ProcessingInstruction", character_data);
    node_getter(in, *processing_instruction, "target", [](Realm::Internals& internals, dom::Node& n) -> Native {
        if (n.type() != dom::NodeType::ProcessingInstruction)
            return internals.interpreter.throw_type_error("Illegal invocation");
        return internals.string(static_cast<dom::ProcessingInstruction&>(n).target);
    });

    js::Object* fragment = define_interface(in, "DocumentFragment", node,
        [](js::Interpreter& interp, Args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            return js::Value::object(internals.wrap(*internals.document->create<dom::DocumentFragment>()));
        });
    install_parent_node(in, *fragment, false);
    // ShadowRoot: its members are ShadowDom.cpp's.
    js::Object* shadow_root = define_interface(in, "ShadowRoot", fragment);
    static constexpr std::string_view shadow_root_event_types[] = { "slotchange" };
    define_event_handlers(in, *shadow_root, shadow_root_event_types);
    node_method(in, *fragment, "getElementById", 1, [](Realm::Internals& internals, dom::Node& n, Args args) -> Native {
        std::optional<std::string> const id = string_argument(internals, args, 0);
        if (!id)
            return std::nullopt;
        return internals.realm.wrap_or_null(element_by_id(n, *id));
    });

    js::Object* doctype = define_interface(in, "DocumentType", node);
    install_child_node(in, *doctype);
    node_getter(in, *doctype, "name", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.string(static_cast<dom::DocumentType&>(n).name); });
    node_getter(in, *doctype, "publicId", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.string(static_cast<dom::DocumentType&>(n).public_identifier); });
    node_getter(in, *doctype, "systemId", [](Realm::Internals& internals, dom::Node& n) -> Native { return internals.string(static_cast<dom::DocumentType&>(n).system_identifier); });

    install_document(in, *node);

    // NodeList and HTMLCollection are Arrays with their own prototypes over
    // Array.prototype: forEach, indexing and length come for free, item()
    // and namedItem() are added.
    js::Object* node_list_proto = define_interface(in, "NodeList", interpreter.intrinsics().array_prototype);
    js::Object* collection_proto = define_interface(in, "HTMLCollection", interpreter.intrinsics().array_prototype);
    js::Object* named_node_map = define_interface(in, "NamedNodeMap", interpreter.intrinsics().array_prototype);
    // A form's elements, whose namedItem answers a name several controls
    // share with a RadioNodeList of them; its value is the checked radio's.
    define_interface(in, "HTMLFormControlsCollection", collection_proto);
    js::Object* radio_node_list = define_interface(in, "RadioNodeList", node_list_proto);
    define_getter(
        in, *radio_node_list, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<std::size_t> const count = collection_length(this_value);
            if (!count)
                return interp.throw_type_error("Illegal invocation");
            Realm::Internals& internals = internals_of(interp);
            for (std::size_t i = 0; i < *count; ++i) {
                dom::Node* const member = internals.realm.node_of(collection_item(this_value, i));
                auto* const radio = member != nullptr && member->is_element() ? static_cast<dom::Element*>(member) : nullptr;
                if (radio != nullptr && radio->is_html("input") && dom::forms::input_type(*radio) == "radio" && control_checked_of(internals, *radio))
                    return internals.string(radio->has_attribute("value") ? attribute_or_empty(*radio, "value") : std::string("on"));
            }
            return internals.string("");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<std::size_t> const count = collection_length(this_value);
            if (!count)
                return interp.throw_type_error("Illegal invocation");
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const wanted = internals.to_utf8(js::argument(args, 0));
            if (!wanted)
                return std::nullopt;
            for (std::size_t i = 0; i < *count; ++i) {
                dom::Node* const member = internals.realm.node_of(collection_item(this_value, i));
                auto* const radio = member != nullptr && member->is_element() ? static_cast<dom::Element*>(member) : nullptr;
                if (radio == nullptr || !radio->is_html("input") || dom::forms::input_type(*radio) != "radio")
                    continue;
                std::string const value = radio->has_attribute("value") ? attribute_or_empty(*radio, "value") : std::string("on");
                if (value == *wanted) {
                    set_control_checked_of(internals, *radio, true);
                    break;
                }
            }
            return js::Value::undefined();
        });
    install_options_collection(in, *define_interface(in, "HTMLOptionsCollection", collection_proto));
    // An Attr is a Node (DOM §4.9.2), though no node of a tree: what a Node
    // has that makes sense of one is the Attr's own to answer.
    js::Object* attr_proto = define_interface(in, "Attr", node);
    install_attributes(in, *attr_proto, *named_node_map);
    auto const item = [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        if (!collection_length(this_value))
            return interp.throw_type_error("Illegal invocation");
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        return collection_item(this_value, to_unsigned_long(*index));
    };
    // length: a live collection's count now; the Array's own length answers
    // for a list that is not live before this is reached.
    auto const length = [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<std::size_t> const count = collection_length(this_value);
        if (!count)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(static_cast<double>(*count));
    };
    define_getter(in, *node_list_proto, "length", length);
    define_getter(in, *collection_proto, "length", length);
    define_operation(interpreter, *node_list_proto, "item", 1, item);
    define_operation(interpreter, *collection_proto, "item", 1, item);
    define_operation(interpreter, *collection_proto, "namedItem", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        if (!collection_length(this_value))
            return interp.throw_type_error("Illegal invocation");
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        if (std::optional<js::Value> const live = collection_named_item(this_value, *name))
            return *live;
        auto* array = static_cast<js::ArrayObject*>(this_value.as_object());
        for (std::uint32_t i = 0; i < array->length(); ++i) {
            dom::Node* node_ptr = internals.realm.node_of(array->element(i));
            if (!node_ptr || !node_ptr->is_element())
                continue;
            auto& e = static_cast<dom::Element&>(*node_ptr);
            if (attribute_or_empty(e, "id") == *name || attribute_or_empty(e, "name") == *name)
                return js::Value::object(internals.wrap(e));
        }
        return js::Value::null();
    });
    // DOMRectReadOnly and DOMRect (Geometry Interfaces §4): a rectangle's
    // four numbers in slots of the object, read through accessors on the
    // prototypes, the read-only interface's without setters; the edges
    // derived from them; fromRect on both interface objects.
    auto const this_rect = [](js::Interpreter& interp, js::Value const& this_value) -> std::optional<RectObject*> {
        if (this_value.is_object()) {
            if (auto* rect = dynamic_cast<RectObject*>(this_value.as_object())) {
                if (rect->refresh) {
                    std::array<double, 4> const now = rect->refresh();
                    rect->x = now[0];
                    rect->y = now[1];
                    rect->width = now[2];
                    rect->height = now[3];
                }
                return rect;
            }
        }
        return interp.throw_type_error("Illegal invocation");
    };
    auto const new_rect = [](js::Interpreter& interp, std::string_view which, double x, double y, double width, double height) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(interp.heap().allocate<RectObject>(internals.prototype(which), internals.realm_record, x, y, width, height));
    };
    auto const rect_constructor = [new_rect](std::string_view which) {
        return [new_rect, which](js::Interpreter& interp, Args args, js::Object*) -> Native {
            double values[4] = { 0, 0, 0, 0 };
            for (std::size_t i = 0; i < 4 && i < args.size(); ++i) {
                std::optional<double> const number = interp.to_number(args[i]);
                if (!number)
                    return std::nullopt;
                values[i] = *number;
            }
            return new_rect(interp, which, values[0], values[1], values[2], values[3]);
        };
    };
    js::Object* read_only = define_interface(in, "DOMRectReadOnly", nullptr, rect_constructor("DOMRectReadOnly"), 0);
    js::Object* rect = define_interface(in, "DOMRect", read_only, rect_constructor("DOMRect"), 0);
    // SVGRect is DOMRect under its old name (Geometry Interfaces §5).
    in.interpreter.global()->put(in.interpreter.key("SVGRect"), *in.interpreter.get(*in.interpreter.global(), in.interpreter.key("DOMRect")),
        js::builtin_attributes);
    auto const slot = [this_rect](double RectObject::* member) {
        return [this_rect, member](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<RectObject*> const r = this_rect(interp, this_value);
            if (!r)
                return std::nullopt;
            return js::Value::number((*r)->*member);
        };
    };
    auto const set_slot = [this_rect](double RectObject::* member) {
        return [this_rect, member](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<RectObject*> const r = this_rect(interp, this_value);
            if (!r)
                return std::nullopt;
            std::optional<double> const number = interp.to_number(js::argument(args, 0));
            if (!number)
                return std::nullopt;
            if ((*r)->refresh && !(*r)->written)
                return internals_of(interp).throw_dom_exception("NoModificationAllowedError", "The object is read only.");
            (*r)->*member = *number;
            if ((*r)->written)
                (*r)->written({ (*r)->x, (*r)->y, (*r)->width, (*r)->height });
            return js::Value::undefined();
        };
    };
    for (auto const& [name, member] : { std::pair { "x", &RectObject::x }, std::pair { "y", &RectObject::y },
             std::pair { "width", &RectObject::width }, std::pair { "height", &RectObject::height } }) {
        define_getter(in, *read_only, name, slot(member));
        define_getter(in, *rect, name, slot(member), set_slot(member));
    }
    auto const rect_side = [this_rect](bool vertical, bool far) {
        return [this_rect, vertical, far](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<RectObject*> const r = this_rect(interp, this_value);
            if (!r)
                return std::nullopt;
            double const start = vertical ? (*r)->y : (*r)->x;
            double const extent = vertical ? (*r)->height : (*r)->width;
            return js::Value::number(far ? std::max(start, start + extent) : std::min(start, start + extent));
        };
    };
    define_getter(in, *read_only, "top", rect_side(true, false));
    define_getter(in, *read_only, "left", rect_side(false, false));
    define_getter(in, *read_only, "bottom", rect_side(true, true));
    define_getter(in, *read_only, "right", rect_side(false, true));
    define_operation(interpreter, *read_only, "toJSON", 0, [this_rect](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RectObject*> const r = this_rect(interp, this_value);
        if (!r)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::Object* json = interp.new_object();
        interp.root(js::Value::object(json));
        double const x = (*r)->x;
        double const y = (*r)->y;
        double const width = (*r)->width;
        double const height = (*r)->height;
        for (auto const& [name, value] : { std::pair { "x", x }, std::pair { "y", y }, std::pair { "width", width }, std::pair { "height", height },
                 std::pair { "top", std::min(y, y + height) }, std::pair { "right", std::max(x, x + width) },
                 std::pair { "bottom", std::max(y, y + height) }, std::pair { "left", std::min(x, x + width) } })
            json->put(interp.key(name), js::Value::number(value));
        return js::Value::object(json);
    });
    // fromRect(init): a rectangle from a dictionary, each member 0 when absent.
    for (auto const& [which, proto] : { std::pair { "DOMRectReadOnly", read_only }, std::pair { "DOMRect", rect } }) {
        std::optional<js::Value> const constructor = proto->get(interpreter, interpreter.key("constructor"), js::Value::object(proto));
        if (!constructor || !constructor->is_object())
            continue;
        define_operation(interpreter, *constructor->as_object(), "fromRect", 0,
            [new_rect, which](js::Interpreter& interp, js::Value const&, Args args) -> Native {
                js::Value const init = js::argument(args, 0);
                if (!init.is_undefined() && !init.is_object())
                    return interp.throw_type_error(std::string("Failed to execute 'fromRect' on '") + which + "': parameter 1 is not of type 'Object'.");
                double values[4] = { 0, 0, 0, 0 };
                if (init.is_object()) {
                    std::size_t i = 0;
                    for (std::string_view const name : { "x", "y", "width", "height" }) {
                        std::optional<js::Value> const member = interp.get(init, name);
                        if (!member)
                            return std::nullopt;
                        if (!member->is_undefined()) {
                            std::optional<double> const number = interp.to_number(*member);
                            if (!number)
                                return std::nullopt;
                            values[i] = *number;
                        }
                        ++i;
                    }
                }
                return new_rect(interp, which, values[0], values[1], values[2], values[3]);
            });
    }
}

}
