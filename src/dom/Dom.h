#pragma once

// The document tree the HTML parser builds. Ownership model for this stage:
// the Document owns every node (a node soup of unique_ptrs); tree structure
// is raw parent/children links, so reparenting — which tree construction does
// constantly (foster parenting, the adoption agency) — is pointer surgery,
// never an ownership move. The JS-facing lifetime model is a separate, later
// decision (see the plan's DOM-lifetime ADR note).

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sashfold::js {
class Object;
}

namespace sashfold::dom {

namespace ns {
inline constexpr std::string_view html = "http://www.w3.org/1999/xhtml";
inline constexpr std::string_view svg = "http://www.w3.org/2000/svg";
inline constexpr std::string_view mathml = "http://www.w3.org/1998/Math/MathML";
inline constexpr std::string_view xlink = "http://www.w3.org/1999/xlink";
inline constexpr std::string_view xml = "http://www.w3.org/XML/1998/namespace";
inline constexpr std::string_view xmlns = "http://www.w3.org/2000/xmlns/";
}

enum class NodeType {
    Document,
    DocumentType,
    DocumentFragment,
    Element,
    Text,
    Comment,
    ProcessingInstruction,
};

enum class QuirksMode {
    No,
    Limited,
    Yes,
};

class Document;
class Element;
class Node;
class ShadowRoot;
void assign_slottables(Element& slot);

// A range's boundary points (DOM §5): nodes and offsets, in UTF-16 code units
// into a node with data and in children otherwise. The documents of its nodes
// keep a range, so their tree's own insertions and removals move a live one,
// and a document that ends first lets go of it: both boundaries become null.
struct Range {
    Node* start_node = nullptr;
    std::uint32_t start_offset = 0;
    Node* end_node = nullptr;
    std::uint32_t end_offset = 0;
    bool live = true; // a StaticRange is kept, never moved
};

// Where a NodeIterator stands (DOM §6.1): the node it last gave, or is about
// to give, and which side of it the iterator is on. Kept with the document
// of its root so that removing a node can move the place out of what is
// removed — the iterator's pre-removing steps — as a live range's
// boundaries are moved.
struct IteratorPlace {
    Node* root = nullptr;
    Node* reference = nullptr;
    bool before_reference = true;
    // Where a traversal in flight has got to, while the filter is asked
    // about that node: the reference stays the last node given until the
    // filter accepts, and a removal the filter makes moves this one too.
    // Null between traversals.
    Node* candidate = nullptr;
    bool before_candidate = true;
};

class Node {
public:
    Node(Document& document, NodeType type)
        : m_document(&document)
        , m_type(type)
    {
    }
    virtual ~Node() = default;

    NodeType type() const { return m_type; }
    Document& document() const { return *m_document; }

    Node* parent() const { return m_parent; }
    std::vector<Node*> const& children() const { return m_children; }
    Node* last_child() const { return m_children.empty() ? nullptr : m_children.back(); }

    // Detaches from any current parent first.
    void append_child(Node& child);
    void insert_before(Node& child, Node* reference); // nullptr reference == append
    void remove(); // detach this node from its parent

    Node* previous_sibling() const;
    // The position among the parent's children; 0 without a parent.
    std::uint32_t index() const;

    bool is_element() const { return m_type == NodeType::Element; }
    bool is_text() const { return m_type == NodeType::Text; }
    // A shadow root (DOM §4.8): a document fragment with a host, the root
    // of a tree of its own.
    bool is_shadow_root() const { return m_is_shadow_root; }

    // Whether this node is connected (DOM §4.2.2): its shadow-including
    // root is its document, so a node in a shadow tree is connected when
    // the tree's host is.
    bool is_connected() const;
    // The node at the top of the tree this one is in: the document, a
    // shadow root, or the root of a detached subtree.
    Node& root();
    Node const& root() const;
    // The same carried on through hosts: a shadow root's is its host's.
    Node& shadow_including_root();
    Node const& shadow_including_root() const;
    // The parent, or for a shadow root its host: one step up the
    // shadow-including tree.
    Node* parent_or_host() const;

    // The slot this node is assigned to (DOM §4.2.2.3): an element or a
    // text node that is a child of a shadow host shows where a <slot> of
    // the host's shadow tree takes it. Null for everything else.
    Element* assigned_slot() const { return m_assigned_slot; }
    // One step up the way styles and the states see the tree: the slot
    // this node is assigned to, else its parent, else — a shadow root —
    // its host. The style marks go up this way, so that a walk down the
    // flat tree meets them.
    Node* style_parent() const;

    // The one script object standing for this node, cached here for the
    // node's lifetime (ADR 0001 §1); null until a script first reaches it.
    // The bindings own it: the script heap's collector decides when it goes,
    // and clears this slot when it does.
    js::Object* wrapper = nullptr;

    // What changed here since styles were last computed from the tree, each
    // as the document's style clock stood when it happened (0: never). A
    // resolver that last read the tree at clock c recomputes what carries a
    // stamp of c or later, so two of them over one document (the shell's,
    // and the one a script's questions go to) each see every change since
    // their own last look, and nothing is ever cleared.
    //   self: this element's own attributes or state changed;
    //   children: a child was inserted or removed, or a child's text changed;
    //   subtree: this node was inserted, and everything in it is new;
    //   descendants: some node below carries one of the three.
    struct StyleMarks {
        std::uint32_t self = 0;
        std::uint32_t children = 0;
        std::uint32_t subtree = 0;
        std::uint32_t descendants = 0;
        // An animation's or a transition's value moved: the element is
        // computed again, and nothing a selector tests has changed, so the
        // change reaches no sibling and no feature of the selectors.
        std::uint32_t animated = 0;
        // An element came or went right before or right after this element
        // among its parent's element children: where places and siblings
        // are read, this is where a change of them starts.
        std::uint32_t siblings = 0;
    };
    StyleMarks const& style_marks() const { return m_style_marks; }
    void mark_style_self();
    void mark_style_animated();
    void mark_style_children();
    void mark_style_subtree();
    // This node's text changed: its parent's children are marked, since
    // :empty and dir=auto read the text an element holds.
    void mark_style_data();

private:
    friend class Document;
    friend class ShadowRoot;
    friend void assign_slottables(Element& slot);
    void mark_style_ancestors(std::uint32_t clock);
    // Marks the element children nearest before and after `at` among this
    // node's children (the element there left out) as beside a change.
    void mark_style_beside(std::size_t at);
    Document* m_document;
    NodeType m_type;
    bool m_is_shadow_root = false;
    Node* m_parent = nullptr;
    std::vector<Node*> m_children;
    Element* m_assigned_slot = nullptr;
    StyleMarks m_style_marks;
};

// FNV-1a over `prefix` (none when it is '\0') and then `text` with its ASCII
// letters lowercased: what the style rule index and its ancestor filter key
// an id ('#'), a class ('.') and a type name (no prefix) by. Quirks mode and
// HTML type names compare without ASCII case, so one key serves every mode;
// the selector's own test decides the case.
inline std::uint32_t folded_name_hash(char prefix, std::string_view text)
{
    std::uint32_t hash = 2166136261u;
    if (prefix != '\0') {
        hash ^= static_cast<unsigned char>(prefix);
        hash *= 16777619u;
    }
    for (char const c : text) {
        unsigned char const byte = static_cast<unsigned char>(c);
        hash ^= byte >= 'A' && byte <= 'Z' ? byte + 0x20u : byte;
        hash *= 16777619u;
    }
    return hash;
}

// The bit an attribute's qualified name takes in Element::SelectorNames::
// attribute_bits, from its folded_name_hash.
inline std::uint64_t attribute_name_bit(std::uint32_t name_hash)
{
    return std::uint64_t { 1 } << (name_hash & 63u);
}
inline std::uint64_t attribute_name_bit(std::string_view qualified_name)
{
    return attribute_name_bit(folded_name_hash('\0', qualified_name));
}

struct Attr {
    std::string local_name;
    std::string value;
    std::string prefix; // "" for ordinary attributes
    std::string namespace_uri; // "" for none
    // A style attribute written through element.style rather than by
    // markup or setAttribute: a page's style policy governs the latter
    // two and lets this one through, as the CSSOM is not inline style.
    bool from_cssom = false;

    // The name as the html5lib tree format prints and sorts it.
    std::string display_name() const
    {
        return prefix.empty() ? local_name : prefix + " " + local_name;
    }
    // The qualified name (DOM §4.9.2): the local name, after the prefix and a
    // colon when there is a prefix.
    std::string qualified_name() const
    {
        return prefix.empty() ? local_name : prefix + ":" + local_name;
    }
    bool has_qualified_name(std::string_view name) const
    {
        if (prefix.empty())
            return local_name == name;
        return name.size() == prefix.size() + 1 + local_name.size() && name.starts_with(prefix) && name[prefix.size()] == ':'
            && name.ends_with(local_name);
    }
};

class Element : public Node {
public:
    Element(Document& document, std::string namespace_uri, std::string local_name)
        : Node(document, NodeType::Element)
        , m_namespace_uri(std::move(namespace_uri))
        , m_local_name(std::move(local_name))
        , m_is_html(m_namespace_uri == ns::html)
        , m_type_hash(folded_name_hash('\0', m_local_name))
    {
        if (m_namespace_uri == ns::svg)
            note_svg_element_made();
    }

    // Put in the page by an extension's script, whose world made it or gave
    // it its shadow tree: what the reader takes for the extension's.
    bool of_extension = false;

    std::string const& namespace_uri() const { return m_namespace_uri; }
    std::string const& local_name() const { return m_local_name; }
    // The namespace prefix the element was written or made with (DOM §4.9):
    // empty for none, which is every element the HTML parser makes.
    std::string const& prefix() const { return m_prefix; }
    void set_prefix(std::string prefix) { m_prefix = std::move(prefix); }
    // The qualified name: the prefix and a colon before the local name
    // when there is a prefix.
    std::string qualified_name() const { return m_prefix.empty() ? m_local_name : m_prefix + ":" + m_local_name; }

    bool is_html() const { return m_is_html; }
    bool is_html(std::string_view name) const { return is_html() && m_local_name == name; }
    bool is_svg(std::string_view name) const { return m_namespace_uri == ns::svg && m_local_name == name; }
    bool is_mathml(std::string_view name) const { return m_namespace_uri == ns::mathml && m_local_name == name; }

    // Whoever takes the attributes to change them has changed this element's
    // style inputs, so the mutable view marks the element as it is handed
    // out; a reader takes the const one.
    // (It moves the document's attribute version too.)
    std::vector<Attr>& attributes();
    std::vector<Attr> const& attributes() const { return m_attributes; }
    Attr const* find_attribute(std::string_view name) const;
    bool has_attribute(std::string_view name) const { return find_attribute(name) != nullptr; }

    // The id and the class names as selectors compare them: the exact text
    // of each (the first "id" and "class" attributes, as find_attribute
    // finds them), with its folded_name_hash, and a bit for every attribute
    // present. Made from the attributes when first asked for after a change
    // to them — every change goes through the mutable attributes() — so a
    // match neither splits the class nor looks an attribute up by name.
    struct SelectorName {
        std::string text;
        std::uint32_t hash = 0;
    };
    struct SelectorNames {
        bool has_id = false;
        SelectorName id; // hash of '#' and the id
        // Hashes of '.' and the name. Split where the CSS tokenizer sees
        // whitespace, in order, a repeated name repeated.
        std::vector<SelectorName> classes;
        // folded_name_hash of each attribute's qualified name, in order.
        std::vector<std::uint32_t> attribute_hashes;
        // attribute_name_bit of each attribute's qualified name: a clear
        // bit means the element has no attribute of that name.
        std::uint64_t attribute_bits = 0;
    };
    SelectorNames const& selector_names() const
    {
        if (m_selector_names_stale)
            make_selector_names();
        return m_selector_names;
    }
    // The folded_name_hash of the local name.
    std::uint32_t type_hash() const { return m_type_hash; }

    // <template> only: its parsed contents live in a separate fragment.
    Node* template_content() const { return m_template_content; }
    void set_template_content(Node* content) { m_template_content = content; }

    // A custom element its definition has made (HTML §4.13.6, "custom"):
    // what :defined asks of an element with a custom element's name, which
    // is undefined until then. The bindings say it, and mark the change.
    bool custom_defined() const { return m_custom_defined; }
    void set_custom_defined(bool defined)
    {
        if (defined != m_custom_defined) {
            m_custom_defined = defined;
            mark_style_self();
        }
    }

    // A popover showing (HTML §6.12, "popover visibility state"): what
    // :popover-open asks. The bindings open and close it, and mark the change.
    bool popover_open() const { return m_popover_open; }
    void set_popover_open(bool open);
    // Whose the value of a control is (HTML §4.10.18.4 and §4.10.5.3.1): its
    // length is held against minlength and maxlength only when the reader
    // typed it, and what they have typed so far may be no value at all (the
    // start of a number, half a date).
    enum class ReaderInput : std::uint8_t { None, Typed, Unreadable };
    ReaderInput reader_input() const { return m_reader_input; }
    void set_reader_input(ReaderInput input) const { m_reader_input = input; }
    // A dialog showing as a modal one (HTML §4.11.4, "is modal"): what :modal
    // asks. The page outside the last of them opened is inert.
    bool modal() const { return m_modal; }
    void set_modal(bool modal);
    // In the top layer (css-position-4 §3): over everything the page stacks.
    bool in_top_layer() const { return m_popover_open || m_modal; }

    // The shadow root this element hosts (DOM §4.9, "shadow host"), or
    // null; attach_shadow makes it, once.
    ShadowRoot* shadow_root() const { return m_slotting ? m_slotting->shadow_root : nullptr; }
    ShadowRoot& attach_shadow();
    // A <slot>'s assigned nodes (DOM §4.2.2.2): the host's children it
    // shows in its place, in tree order. Empty for any other element, and
    // for a slot that shows its own children instead.
    std::vector<Node*> const& assigned_nodes() const;
    // A <slot>'s manually assigned nodes, which slot.assign() names and a
    // shadow root with manual slot assignment reads.
    std::vector<Node*> const& manually_assigned_nodes() const;
    void set_manually_assigned_nodes(std::vector<Node*> nodes);
    bool is_slot() const { return is_html("slot"); }

    // The last remembered size (css-sizing-4 §6.3): the content box an
    // element with contain-intrinsic-size: auto last had while its contents
    // were not skipped, in its own writing mode's axes, recorded when
    // resize observations are; layout reads it under size containment.
    struct RememberedSize {
        float inline_size = 0;
        float block_size = 0;
    };
    mutable std::optional<RememberedSize> last_remembered_size;

    // The last successful position option (css-anchor-position-1 §4.2):
    // which of its position-try-fallbacks an anchored box last fit in (-1:
    // its own styles) and what the fallbacks were then, recorded when resize
    // observations are; layout keeps to it while it fits.
    struct LastTry {
        int option = -1;
        std::string signature;
    };
    // The remembered scroll offset (css-anchor-position-1 §3.4): how far
    // the scrollers between an anchored box's default anchor and its
    // containing block stood when the box was last placed afresh — when it
    // began to make a box, or took another position option — and which
    // option that was. Layout lays the box out as if they still stood
    // there, and it is moved by how far they have gone since.
    struct AnchorRemembered {
        float x = 0;
        float y = 0;
        int option = -1;
    };
    mutable std::optional<AnchorRemembered> anchor_remembered;

private:
    friend class Document;
    friend void assign_slottables(Element& slot);
    // What only a shadow host or a slot has, kept apart so that every
    // other element pays one pointer for it.
    struct Slotting {
        ShadowRoot* shadow_root = nullptr;
        std::vector<Node*> assigned_nodes;
        std::vector<Node*> manually_assigned_nodes;
    };
    Slotting& slotting();
    // Tells the document when the element is one of SMIL's animation
    // elements (out of line: the document is not declared yet).
    void note_svg_element_made();
    void make_selector_names() const;
    std::string m_namespace_uri;
    std::string m_local_name;
    bool m_is_html;
    std::uint32_t m_type_hash;
    std::string m_prefix;
    std::vector<Attr> m_attributes;
    mutable SelectorNames m_selector_names;
    mutable bool m_selector_names_stale = true;
    Node* m_template_content = nullptr;
    std::unique_ptr<Slotting> m_slotting;
    bool m_custom_defined = false;
    bool m_popover_open = false;
    mutable ReaderInput m_reader_input = ReaderInput::None;
    bool m_modal = false;
};

class Text : public Node {
public:
    explicit Text(Document& document)
        : Node(document, NodeType::Text)
    {
    }
    std::string data; // UTF-8 (WTF-8 internally)
    // A CDATASection (DOM §4.12) is a Text node in all but its name and
    // number, and in not being an exclusive Text node: normalize() leaves it.
    bool cdata_section = false;
};

class Comment : public Node {
public:
    explicit Comment(Document& document)
        : Node(document, NodeType::Comment)
    {
    }
    std::string data;
};

class ProcessingInstruction : public Node {
public:
    explicit ProcessingInstruction(Document& document)
        : Node(document, NodeType::ProcessingInstruction)
    {
    }
    std::string target;
    std::string data;
};

class DocumentType : public Node {
public:
    explicit DocumentType(Document& document)
        : Node(document, NodeType::DocumentType)
    {
    }
    std::string name;
    std::string public_identifier;
    std::string system_identifier;
};

class DocumentFragment : public Node {
public:
    explicit DocumentFragment(Document& document)
        : Node(document, NodeType::DocumentFragment)
    {
    }
};

// A shadow root (DOM §4.8): the root of a shadow tree, a document fragment
// that has a host and no parent. What is in it is shown in the host's
// place, the host's own children only where a <slot> of the tree takes
// them. It lives as long as its host does.
class ShadowRoot final : public DocumentFragment {
public:
    enum class Mode { Open, Closed };
    enum class SlotAssignment { Named, Manual };

    ShadowRoot(Document& document, Element& host);

    Element& host() const { return *m_host; }
    Mode mode = Mode::Open;
    SlotAssignment slot_assignment = SlotAssignment::Named;
    bool delegates_focus = false;
    bool clonable = false;
    bool serializable = false;
    // Made by the parser from a <template shadowrootmode> (HTML §13.2.6.4.7).
    bool declarative = false;
    bool available_to_element_internals = false;

    // The tree's <slot> elements in tree order, found again after a slot
    // was inserted, removed or renamed.
    std::vector<Element*> const& slots() const;
    void slots_changed() { m_slots_stale = true; }

private:
    Element* m_host;
    mutable std::vector<Element*> m_slots;
    mutable bool m_slots_stale = true;
};

// A stylesheet as the CSS object model has it (CSSOM §6.1), shared between
// the script's CSSStyleSheet and the document the sheets are collected
// from: once a script changes the sheet through the object model, its text
// stands for it in place of what its element carries — for as long as the
// element still carries `source`, the text the object model read it from
// (a script that rewrites a <style> element's text replaces the sheet).
// `disabled` leaves it out of the cascade; `version` moves with every
// change, so that the sheets are collected again. The text is written only
// when it is asked for, by `write`: a page inserting rules one by one, as
// the style-in-script libraries do, asks for it once per collection.
struct ScriptedSheet {
    bool changed = false;
    bool disabled = false;
    std::uint64_t version = 0;
    // Which sheet this is for as long as the process runs: a freed sheet's
    // address can be another sheet's, its id never is.
    std::uint64_t const id = next_id.fetch_add(1, std::memory_order_relaxed);
    std::string source;
    std::function<std::string()> write;

    std::string const& text()
    {
        if (m_stale && write) {
            m_text = write();
            m_stale = false;
        }
        return m_text;
    }
    // A change through the object model: written again when next asked.
    void touch()
    {
        changed = true;
        m_stale = true;
        ++version;
    }

private:
    std::string m_text;
    bool m_stale = false;
    static inline std::atomic<std::uint64_t> next_id { 1 };
};

// What a document's animations hang on (css::DocumentAnimations): held by
// the document, so that every resolver over it and its scripts see one set.
class Document;
struct DocumentAnimationsBase {
    virtual ~DocumentAnimationsBase() = default;
    // Nodes of this document have been adopted by another: what is kept
    // here by element goes with them or ends, so that nothing of theirs
    // is read once the other document has ended.
    virtual void nodes_adopted_by(Document& other) = 0;
};

// What a document's SMIL animations hang on (svg::SmilTimeline).
class Element;
struct DocumentSmilBase {
    virtual ~DocumentSmilBase() = default;
    // The element's class as an animation has it at this moment; null
    // when none animates it.
    virtual std::string const* animated_class(Element const&) const = 0;
};

// What a document's scripts registered with CSS.registerProperty hangs on
// (css::RegisteredProperties.h).
struct DocumentRegistrationsBase {
    virtual ~DocumentRegistrationsBase() = default;
};

// An element's class as its style sees it: what a SMIL animation makes of
// the attribute while one animates it (selectors match the animated
// value), else what is written. Null for none.
std::string const* style_class(Element const& element);

class Document : public Node {
public:
    Document()
        : Node(*this, NodeType::Document)
    {
    }
    ~Document() override;

    // The sheets the object model has a say in: those of <style> and
    // <link> elements, by element (a document's nodes live as long as it
    // does), and those adopted onto the document or onto a shadow root,
    // by the root, each root's in the order adopted.
    std::vector<std::pair<Element const*, std::shared_ptr<ScriptedSheet>>> scripted_sheets;
    std::unordered_map<Node const*, std::vector<std::shared_ptr<ScriptedSheet>>> adopted_sheets;
    // The sheets the host put on the document from outside it — an
    // extension's — which are no node's and which no script of the page's
    // sees: the reader's own, of the cascade's user origin, or the
    // author's, ahead of the document's sheets or after them. The key says
    // what each is taken off again by; the version moves with each change.
    struct HostSheet {
        std::string key;
        std::string text;
        std::string base; // what its addresses are against; empty: the document's
        bool user = false;
        bool ahead = false;
    };
    std::vector<HostSheet> host_sheets;
    std::uint64_t host_sheets_version = 0;
    // The faces a script added to document.fonts, as the @font-face rules
    // they amount to, collected after every other sheet; the version moves
    // with each change.
    std::string script_font_faces;
    std::uint64_t script_font_faces_version = 0;
    // The document's animations, made when something first animates here.
    std::unique_ptr<DocumentAnimationsBase> animations;
    // Its SMIL animations (<animate> and its kin), made when one of those
    // elements is first seen at work; `has_smil_elements` says one was ever
    // made for this document, which is all a document without any pays.
    std::unique_ptr<DocumentSmilBase> smil;
    bool has_smil_elements = false;
    // The zoom and pan a script gave an outermost <svg> (SVG 2 §5.1.6:
    // currentScale and currentTranslate), for those it gave one.
    struct SvgZoomAndPan {
        double scale = 1;
        double x = 0;
        double y = 0;
    };
    std::unordered_map<Element const*, SvgZoomAndPan> svg_zoom_and_pan;
    std::function<void()> on_smil_element_made;
    std::unique_ptr<DocumentRegistrationsBase> registered_properties;
    // Told when they are made, by a style or a script: what a realm hears to
    // give them its clock and run their frames.
    std::function<void()> on_animations_made;
    std::shared_ptr<ScriptedSheet> scripted_sheet(Element const& element) const
    {
        for (auto const& [owner, sheet] : scripted_sheets) {
            if (owner == &element)
                return sheet;
        }
        return nullptr;
    }
    std::vector<std::shared_ptr<ScriptedSheet>> const* adopted(Node const& root) const
    {
        auto const found = adopted_sheets.find(&root);
        return found == adopted_sheets.end() ? nullptr : &found->second;
    }

    // The states selectors ask after that the tree does not hold
    // (selectors-4 §9, §10, §13): the element under the pointer, the one
    // being pressed, the one with the focus and whether that focus is shown,
    // the URL's target, the one shown full screen. Each setter marks the
    // elements whose state it turned — for hover and press the element and
    // its ancestors, for focus the focused one and the ancestors that hold
    // it (:focus-within) — so a restyle computes those and what they reach.
    Element const* hovered() const { return m_hovered; }
    Element const* active() const { return m_active; }
    Element const* focused() const { return m_focused; }
    bool focus_visible() const { return m_focus_visible; }
    Element const* target() const { return m_target; }
    Element const* fullscreen() const { return m_fullscreen; }
    // `control` is the one that the label pointed at or pressed is for: it is
    // hovered or pressed with its label (HTML §4.16.3).
    void set_hovered(Element const* element, Element const* control = nullptr)
    {
        set_chain_state(m_hovered, element);
        set_one_state(m_hovered_control, control);
    }
    void set_active(Element const* element, Element const* control = nullptr)
    {
        set_chain_state(m_active, element);
        set_one_state(m_active_control, control);
    }
    void set_focused(Element const* element, bool visible);
    void set_target(Element const* element) { set_one_state(m_target, element); }
    void set_fullscreen(Element const* element) { set_one_state(m_fullscreen, element); }
    // The popovers and dialogs open now, in the order they were opened, which
    // is the order the top layer stacks in; a dialog the markup opened is not
    // among them. And the last modal one, which leaves the rest of the
    // document inert, or null.
    std::vector<Element*> const& showing() const { return m_showing; }
    void note_showing(Element& element, bool open);
    Element const* blocking() const;
    // The groups their close watchers are in (HTML §6.13.1): one press of
    // Escape closes the last group. A new group is only for what is opened
    // after the reader acted; everything else joins the last one.
    std::vector<std::vector<Element*>> close_groups;
    std::size_t close_groups_allowed = 1;
    bool close_group_next = true;
    void watch_close(Element& element);
    // The reader acted on the page.
    void note_activation()
    {
        if (close_group_next)
            ++close_groups_allowed;
        close_group_next = false;
    }
    // The button each open popover was opened from, and those auto popovers
    // open as hints, having been opened inside one.
    std::unordered_map<Element const*, Element const*> opened_from;
    std::unordered_set<Element const*> open_as_hint;
    // What had the focus before each of them took it.
    std::unordered_map<Element const*, Element const*> focus_before;
    // Told each time this document's focused element changes — a focus
    // moved by the reader, a script, the shell, a frame's container taking
    // the focus chain, the focused element leaving the tree — with the one
    // focused now (null: the viewport). Where an accessibility model hears
    // of focus; called on the thread that owns the document.
    std::function<void(Element const*)> focus_listener;
    // Whether the element or one inside it is hovered, pressed, focused.
    bool holds_hover(Element const& element) const { return m_hovered_control == &element || holds(m_hovered, element); }
    bool holds_active(Element const& element) const { return m_active_control == &element || holds(m_active, element); }
    bool holds_focus(Element const& element) const { return holds(m_focused, element); }
    // Moves with every change of those states, and with a control's
    // checkedness or value that the host changed: a host that restyles only
    // after a script watches this as well.
    std::uint64_t state_version() const { return m_state_version; }
    void note_state_change() { ++m_state_version; }
    // Move with every change of the tree (a child inserted or removed, by
    // the parser or a script) and of any element's attributes: what the live
    // collections (DOM §4.2.10) compare to know their members are current.
    std::uint64_t tree_version() const { return m_tree_version; }
    std::uint64_t attribute_version() const { return m_attribute_version; }
    void note_tree_change() { ++m_tree_version; }
    void note_attribute_change() { ++m_attribute_version; }
    // Moves with every change of the data of a text, comment or processing
    // instruction that a script makes.
    std::uint64_t data_version() const { return m_data_version; }
    void note_data_change() { ++m_data_version; }
    // Moves with every change to the flat tree (DOM §4.2.2.3): the tree's,
    // a shadow root attached, a slot's assigned nodes. What keeps an order
    // of the flat tree compares it.
    std::uint64_t flat_tree_version() const { return m_tree_version + m_flat_version; }
    // This document alone among every one the process has made: what a
    // cache keyed by a document survives the document's address being
    // reused by another with.
    std::uint64_t serial() const { return m_serial; }
    void note_flat_tree_change() { ++m_flat_version; }
    // A form control's live checkedness, which the host keeps (what the
    // reader toggled, what a script set); nothing for one the host has no
    // say over, whose checked attribute then answers. Whoever changes it
    // marks the element.
    std::function<std::optional<bool>(Element const&)> live_checked;
    // The same for a text control's value (what was typed), which
    // :placeholder-shown and the validity states read.
    std::function<std::optional<std::string>(Element const&)> live_value;
    // Constraint validation's state that is not in the tree (dom/Forms.h):
    // the message setCustomValidity gave a control, and what a custom
    // element's ElementInternals.setValidity said — its flags (the bits of
    // forms::Validity, in order) and message; its custom states
    // (CustomStateSet, :state()). Keyed by element: the document is an arena,
    // its elements outlive the entries. Whoever writes them marks the state.
    std::unordered_map<Element const*, std::string> custom_validity;
    // The text an output had before a script set its value, which a form's
    // reset puts back (§4.10.12's default value override).
    std::unordered_map<Element const*, std::string> output_defaults;
    // The form the parser gave a control that is not inside it (HTML
    // §13.2.6.1): a form opened between a table's rows holds none of the
    // fields in its cells, and owns them all the same, until either leaves
    // the tree the other is in or the control names a form itself.
    std::unordered_map<Element const*, Element const*> parser_form_owners;
    // The names each form's elements were reached by (its past names map).
    std::unordered_map<Element const*, std::vector<std::pair<std::string, Element*>>> past_form_names;
    // The checkboxes a script showed as neither on nor off (indeterminate).
    std::unordered_set<Element const*> indeterminate;
    struct InternalsValidity {
        std::uint16_t flags = 0;
        std::string message;
    };
    std::unordered_map<Element const*, InternalsValidity> internals_validity;
    std::unordered_map<Element const*, std::vector<std::string>> custom_states;
    // What the accessibility semantics read that is not in the tree, kept
    // the same way: ElementInternals' role and ARIA properties (ARIA §10.2,
    // the element's default semantics, which its own attributes override),
    // by content attribute name ("role", "aria-label"); the elements an
    // ARIAMixin element-reference attribute was given from script
    // (ariaLabelledByElements = [...], HTML §2.6.1 "explicitly set
    // attr-elements"), by content attribute name; and the announcements
    // ariaNotify() asked for (the last few, for an accessibility tree to
    // take when it next updates). Whoever writes them marks the element.
    std::unordered_map<Element const*, std::unordered_map<std::string, std::string>> internals_aria;
    std::unordered_map<Element const*, std::unordered_map<std::string, std::vector<Element*>>> aria_element_references;
    // What the last remembered sizes are taken from: each element the last
    // layout gave a box with contain-intrinsic-size: auto whose contents
    // were not skipped, and its content box then; and the elements of this
    // document that hold a remembered size (an adopted one leaves).
    struct RememberedCandidate {
        Element const* element = nullptr;
        Element::RememberedSize size;
    };
    mutable std::vector<RememberedCandidate> remembered_candidates;
    mutable std::vector<Element const*> remembering;
    // The same for the last successful position options: the option each
    // box with fallbacks took in the last layout and whether it fit there,
    // and the option each box that has one last fit in. A box is an element
    // and which of its boxes: 0 its own, 1 ::before, 2 ::after, 3 ::backdrop.
    struct TryCandidate {
        Element const* element = nullptr;
        int box = 0;
        Element::LastTry tried;
        bool fits = false;
    };
    mutable std::vector<TryCandidate> try_candidates;
    mutable std::map<std::pair<Element const*, int>, Element::LastTry> last_tries;
    // The elements that hold a remembered scroll offset.
    mutable std::vector<Element const*> anchor_remembering;
    struct AriaNotification {
        Element const* element = nullptr; // null: the document itself
        std::string text;
        std::string priority; // "normal" or "high"
    };
    std::vector<AriaNotification> aria_notifications;
    // The form-associated custom elements (HTML §4.13.4): autonomous custom
    // elements whose class said formAssociated, from the moment they are
    // theirs. They are listed, labelable, resettable and submittable, and
    // can be disabled.
    std::unordered_set<Element const*> form_associated_custom;
    // What one submits (ElementInternals.setFormValue), absent for null: a
    // value under its own name, or a list of entries named by themselves (a
    // file is its name here).
    struct InternalsFormValue {
        bool is_list = false;
        std::string value;
        std::vector<std::pair<std::string, std::string>> entries;
    };
    std::unordered_map<Element const*, InternalsFormValue> internals_form_values;
    // Whether a value matches a pattern attribute (§4.10.5.3.6: the pattern
    // compiled as a JavaScript regular expression with the v flag, anchored);
    // nothing when the pattern does not compile, or no engine is here to say.
    std::function<std::optional<bool>(std::string_view pattern, std::string_view value)> pattern_matches;

    QuirksMode quirks_mode = QuirksMode::No;
    // HTML's "parser cannot change the mode": a page made for a text or a
    // picture is in no-quirks mode, with no doctype to say so.
    bool mode_is_fixed = false;
    // Whether the parser makes a shadow root of a `<template shadowrootmode>`
    // (HTML §13.2.6.4.4, "allow declarative shadow roots"): a document that
    // was navigated to does, and one a script had parsed from a string —
    // DOMParser, innerHTML's fragment — does not, unless it asked
    // (setHTMLUnsafe, parseHTMLUnsafe).
    bool allow_declarative_shadow_roots = true;
    // Whether this is an XML document rather than an HTML one (DOM §4.5), and
    // the content type a document made by script reports; a loaded
    // document's content type is its realm's.
    bool xml = false;
    // Made by `new Document()`: a Document to script, neither an
    // HTMLDocument nor an XMLDocument (DOM §4.5.1).
    bool plain = false;
    // The name of the encoding its bytes were in (document.characterSet).
    std::string encoding = "UTF-8";
    // Whether a rule of the page's reads :hover or :active, as its styles
    // were last resolved: without one a move of the pointer changes none.
    mutable bool pointer_states_read = true;
    std::string content_type = "text/html";
    // The address a document that is no realm's own was read from (a response
    // read as a document, a string parsed by a page); empty for about:blank.
    std::string url;

    template<typename T, typename... Args>
    T* create(Args&&... args)
    {
        auto node = std::make_unique<T>(*this, std::forward<Args>(args)...);
        T* raw = node.get();
        m_nodes.push_back(std::move(node));
        if constexpr (std::is_base_of_v<Element, T>) {
            if (raw->is_html("base"))
                ++m_base_elements;
        }
        return raw;
    }

    // Whether a base element was ever made for this document or moved into
    // it. Most documents have none, and for them the document base URL is
    // the document's own, with no walk of the tree to find that out.
    bool may_have_base() const { return m_base_elements != 0; }

    // Whether a shadow root was ever attached in this document or moved
    // into it. Most documents have none, and for them an insertion or a
    // removal does none of the slot work.
    bool has_shadow_trees() const { return m_shadow_roots != 0; }
    // The slots whose assigned nodes changed and have not been told yet
    // (DOM §4.2.2.5 "signal a slot change"), in the order signalled: the
    // bindings fire slotchange at each when mutation observers are next
    // notified, and `on_slot_signal` is how they are asked to do that.
    std::vector<Element*> signal_slots;
    std::function<void()> on_slot_signal;
    void signal_slot_change(Element& slot);
    // A node that stays in the tree and is no longer drawn — it lost its
    // slot, or its parent took a shadow tree: the styles kept for what is
    // in it are let go of, as a removed node's are.
    void forget_styles_in(Node& node);
    // How many there have been: a number that moves when the parser makes
    // one, for whoever keeps the base URL it last worked out.
    std::uint32_t base_elements_made() const { return m_base_elements; }

    // Moves `node` and its whole subtree into this document's arena from
    // the document that made them (DOM §4.2.4 "adopt"), so a node parsed or
    // created by another document can be inserted here and outlive it. A
    // node already of this document is left alone. The node is detached from
    // its old parent first.
    void adopt(Node& node);

    // Every node this document owns, in its tree or not: one made and never
    // inserted, a removed subtree, template contents.
    std::vector<std::unique_ptr<Node>> const& owned_nodes() const { return m_nodes; }

    // The ranges with a boundary among this document's nodes.
    std::vector<Range*> const& ranges() const { return m_ranges; }
    // The iterators' places whose root is one of this document's nodes.
    std::vector<IteratorPlace*> const& places() const { return m_places; }

    // The clock the nodes' style marks are stamped with. A resolver moves
    // it on as it reads the tree, and keeps the value it moved it to: what
    // changes after that carries that stamp or a later one. Moving the clock
    // changes nothing in the tree, so a reader of a const document may.
    std::uint32_t style_clock() const { return m_style_clock; }
    std::uint32_t advance_style_clock() const;
    // Everything must be computed again: a change no mark on a node can say,
    // such as the fonts the page is measured in. The stamp it was made at.
    void mark_style_everything() { m_style_everything = m_style_clock; }
    std::uint32_t style_everything_at() const { return m_style_everything; }
    // The elements taken out of the document's tree, each with the clock
    // when it went, so that a resolver can drop the styles it keeps for
    // them without ever reading the element (which another document may
    // have adopted and freed since). The list is let go of when it grows
    // long; a resolver that last looked before `style_removals_from` cannot
    // know what went, and computes everything.
    struct StyleRemoval {
        std::uint32_t at;
        Element const* element;
    };
    std::vector<StyleRemoval> const& style_removals() const { return m_style_removals; }
    std::uint32_t style_removals_from() const { return m_style_removals_from; }

private:
    friend class Node;
    friend void set_range(Range&, Node*, std::uint32_t, Node*, std::uint32_t);
    friend void release_range(Range&);
    friend void hold_place(IteratorPlace&);
    friend void release_place(IteratorPlace&);
    void note_style_removal(Element const& element);
    void set_chain_state(Element const*& held, Element const* element);
    void set_one_state(Element const*& held, Element const* element);
    static bool holds(Element const* held, Element const& element);
    Element const* m_hovered = nullptr;
    Element const* m_hovered_control = nullptr;
    Element const* m_active = nullptr;
    Element const* m_active_control = nullptr;
    Element const* m_focused = nullptr;
    bool m_focus_visible = false;
    Element const* m_target = nullptr;
    Element const* m_fullscreen = nullptr;
    std::vector<Element*> m_showing;
    std::uint64_t m_state_version = 0;
    std::uint64_t m_tree_version = 0;
    std::uint64_t m_flat_version = 0;
    std::uint64_t m_serial = next_serial();
    static std::uint64_t next_serial()
    {
        static std::atomic<std::uint64_t> counter { 0 };
        return ++counter;
    }
    std::uint64_t m_attribute_version = 0;
    std::uint64_t m_data_version = 0;
    std::vector<std::unique_ptr<Node>> m_nodes;
    std::vector<Range*> m_ranges;
    std::vector<IteratorPlace*> m_places;
    std::uint32_t m_base_elements = 0;
    friend class ShadowRoot;
    std::uint32_t m_shadow_roots = 0;
    mutable std::uint32_t m_style_clock = 1;
    std::uint32_t m_style_everything = 0;
    std::vector<StyleRemoval> m_style_removals;
    std::uint32_t m_style_removals_from = 0;
};

// Deep-copies a subtree; the clone's nodes are owned by `document`. A host's
// shadow root is copied with it when the root is clonable (DOM §4.5 "clone
// a node").
Node* clone_subtree(Node const& node, Document& document);
// The clonable shadow root of `source` copied onto `clone`, its tree whole
// whether or not the host's own children are copied; nothing for a host
// without one.
void clone_shadow_root(Element const& source, Element& clone);

// A name a page may give an element of its own (HTML §4.13.1): a lowercase
// ASCII start, a dash somewhere after it, no uppercase, and none of the
// hyphenated names SVG and MathML took first. And a name whose element may
// host a shadow tree (DOM §4.9 "valid shadow host name"): such a name, or
// one of the HTML elements a page may give one.
bool is_valid_custom_element_name(std::string_view name);
bool is_valid_shadow_host_name(std::string_view name);

// --- Slots (DOM §4.2.2.3 to §4.2.2.5) ---------------------------------------
//
// A slottable is an element or a text node; a slot is an HTML <slot>
// element, which does something only in a shadow tree. Insertion and
// removal run these themselves; whoever changes a `slot` or a slot's `name`
// attribute says so with the two functions at the end.

// "Find a slot": the slot of the parent's shadow tree that takes this
// child of a shadow host — by name, or by slot.assign() where the root
// assigns manually — or null. `open_only` answers null for a closed tree.
Element* find_slot(Node const& slottable, bool open_only = false);
// "Find slottables": the host's children this slot takes, in tree order.
std::vector<Node*> find_slottables(Element const& slot);
// "Find flattened slottables": the same with a slot among them replaced by
// what it takes in turn, and a slot that takes nothing by its own children.
std::vector<Node*> find_flattened_slottables(Element const& slot);
// "Assign slottables" for one slot and for every slot of a tree, and
// "assign a slot" for one slottable. A slot whose nodes changed is signalled.
void assign_slottables(Element& slot);
void assign_slottables_for_tree(Node& root);
void assign_a_slot(Node& slottable);
// An element's `slot` attribute, or a slot's `name`, was set, changed or
// removed.
void slot_attribute_changed(Element& element);
void slot_name_changed(Element& slot);

// --- The flat tree (CSS Scoping §2.5) ---------------------------------------
//
// What is drawn: a host's place is taken by its shadow tree, and a slot's by
// the nodes assigned to it, or by its own children when it has none.

// The node's children there: a host's shadow root's, a slot's assigned
// nodes, anything else's own.
std::vector<Node*> const& flat_children(Node const& node);
// Its parent there: the slot it is assigned to, the host for a child of a
// shadow root, otherwise its parent — and null for a node that is not in
// the flat tree at all: a host's child that no slot takes, a slot's own
// child while the slot shows assigned nodes, a shadow root.
Node* flat_parent(Node const& node);

// The node and everything below it with the shadow trees of the hosts
// among them (DOM §4.2.2.1 "shadow-including inclusive descendants"), in
// shadow-including tree order: a host, its shadow tree, then its children.
template<typename Node_, typename Visit>
void for_each_shadow_including(Node_& node, Visit&& visit)
{
    visit(node);
    if (node.is_element()) {
        if (ShadowRoot* const shadow = static_cast<Element const&>(node).shadow_root())
            for_each_shadow_including(static_cast<Node_&>(*static_cast<Node*>(shadow)), visit);
    }
    // A copy: the visit may move children about.
    std::vector<Node*> const children = node.children();
    for (Node* const child : children)
        for_each_shadow_including(static_cast<Node_&>(*child), visit);
}

// Sets a range's boundaries, keeping the range with its nodes' documents.
void set_range(Range&, Node* start_node, std::uint32_t start_offset, Node* end_node, std::uint32_t end_offset);
// Takes a range from its documents; both boundaries become null.
void release_range(Range&);
// Keeps a place with its root's document for as long as it is held, and
// lets it go; a place whose document ended holds nothing.
void hold_place(IteratorPlace&);
void release_place(IteratorPlace&);
// The live range steps of the character data algorithms, in UTF-16 code
// units: `count` units at `offset` replaced by `inserted` of them (DOM §4.10
// "replace data"), a Text node split at `offset` once `new_node` follows it
// (§4.11 "split a Text node"), and normalize() folding `merged` into `into`
// at `length` (§4.4).
void ranges_data_replaced(Node&, std::uint32_t offset, std::uint32_t count, std::uint32_t inserted);
void ranges_text_split(Node&, std::uint32_t offset, Node& new_node);
void ranges_text_merged(Node& into, Node& merged, std::uint32_t length);

}
