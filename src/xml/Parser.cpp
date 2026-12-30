#include "xml/Parser.h"

#include "core/Unicode.h"
#include "html/Encoding.h"
#include "html/Entities.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::xml {

namespace {

using dom::Document;
using dom::Element;
using dom::Node;

// --- Characters (XML §2.2, §2.3) ------------------------------------------------

constexpr bool is_space(char32_t c)
{
    return c == 0x20 || c == 0x9 || c == 0xA || c == 0xD;
}

constexpr bool is_char(char32_t c)
{
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD)
        || (c >= 0x10000 && c <= 0x10FFFF);
}

constexpr bool is_name_start(char32_t c)
{
    return c == ':' || c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c <= 0xD6)
        || (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) || (c >= 0x370 && c <= 0x37D) || (c >= 0x37F && c <= 0x1FFF)
        || (c >= 0x200C && c <= 0x200D) || (c >= 0x2070 && c <= 0x218F) || (c >= 0x2C00 && c <= 0x2FEF)
        || (c >= 0x3001 && c <= 0xD7FF) || (c >= 0xF900 && c <= 0xFDCF) || (c >= 0xFDF0 && c <= 0xFFFD)
        || (c >= 0x10000 && c <= 0xEFFFF);
}

constexpr bool is_name_char(char32_t c)
{
    return is_name_start(c) || c == '-' || c == '.' || (c >= '0' && c <= '9') || c == 0xB7 || (c >= 0x300 && c <= 0x36F)
        || (c >= 0x203F && c <= 0x2040);
}

constexpr bool is_public_id_char(char32_t c)
{
    if (c == 0x20 || c == 0xD || c == 0xA || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
        return true;
    for (char32_t const allowed : std::u32string_view(U"-'()+,./:=?;!*#@$_%")) {
        if (c == allowed)
            return true;
    }
    return false;
}

// The document types whose entities an XML parser knows without reading
// their external subsets (HTML §14.2).
bool has_known_entities(std::string_view public_identifier)
{
    static constexpr std::string_view known[] = {
        "-//W3C//DTD XHTML 1.0 Transitional//EN",
        "-//W3C//DTD XHTML 1.1//EN",
        "-//W3C//DTD XHTML 1.0 Strict//EN",
        "-//W3C//DTD XHTML 1.0 Frameset//EN",
        "-//W3C//DTD XHTML Basic 1.0//EN",
        "-//W3C//DTD XHTML 1.1 plus MathML 2.0//EN",
        "-//W3C//DTD XHTML 1.1 plus MathML 2.0 plus SVG 1.1//EN",
        "-//W3C//DTD MathML 2.0//EN",
        "-//WAPFORUM//DTD XHTML Mobile 1.0//EN",
    };
    return std::find(std::begin(known), std::end(known), public_identifier) != std::end(known);
}

// HTML's named character references, by name without the semicolon.
std::optional<std::u32string> html_entity(std::u32string_view name)
{
    std::string key;
    for (char32_t const c : name) {
        if (c > 0x7F)
            return std::nullopt;
        key += static_cast<char>(c);
    }
    key += ';';
    auto const found = std::lower_bound(std::begin(html::named_entities), std::end(html::named_entities), key,
        [](html::NamedEntity const& entity, std::string const& wanted) { return entity.name < wanted; });
    if (found == std::end(html::named_entities) || found->name != key)
        return std::nullopt;
    std::u32string value(1, found->first);
    if (found->second != 0)
        value += found->second;
    return value;
}

// --- The parser -----------------------------------------------------------------

struct Failure { };

struct Entity {
    std::u32string text;
    // Declared with an external identifier: nothing of it is read, so a
    // reference to it in content gives nothing.
    bool external = false;
    bool unparsed = false; // NDATA
};

struct AttributeDefault {
    std::u32string name;
    std::u32string value;
};

struct RawAttribute {
    std::u32string name;
    std::u32string value;
};

struct Open {
    Element* element = nullptr;
    std::u32string name;
    std::size_t bindings = 0; // how many namespace bindings stood before it
    // Where its children go: the element, or a template's contents.
    Node* children = nullptr;
};

struct Binding {
    std::u32string prefix; // empty: the default namespace
    std::string uri;
};

class Parser {
public:
    Parser(Document& document, Options const& options)
        : m_document(document)
        , m_options(options)
    {
    }

    std::optional<Error> parse_document(std::u32string text)
    {
        m_storage = normalize_line_ends(std::move(text));
        m_text = m_storage;
        m_root = &m_document;
        try {
            document_entity();
        } catch (Failure const&) {
            return m_error;
        }
        return std::nullopt;
    }

    std::optional<Error> parse_fragment(Node& into, Element const* context, std::u32string text)
    {
        m_storage = normalize_line_ends(std::move(text));
        m_text = m_storage;
        m_root = &into;
        m_fragment = true;
        // The namespace declarations in scope at the context element, the
        // outermost first, so that a nearer one is found first.
        std::vector<Element const*> chain;
        for (Node const* node = context; node != nullptr; node = node->parent()) {
            if (node->is_element())
                chain.push_back(static_cast<Element const*>(node));
        }
        for (auto ancestor = chain.rbegin(); ancestor != chain.rend(); ++ancestor) {
            for (dom::Attr const& attribute : (*ancestor)->attributes()) {
                if (attribute.namespace_uri != dom::ns::xmlns)
                    continue;
                if (attribute.prefix.empty() && attribute.local_name == "xmlns")
                    m_bindings.push_back({ {}, attribute.value });
                else if (attribute.prefix == "xmlns")
                    m_bindings.push_back({ decode_utf8(attribute.local_name), attribute.value });
            }
            // An element made by script has its namespace without having
            // declared it.
            Element const& element = **ancestor;
            std::u32string const prefix = decode_utf8(element.prefix());
            if (lookup(prefix).value_or(std::string()) != element.namespace_uri() && (!prefix.empty() || !element.namespace_uri().empty()))
                m_bindings.push_back({ prefix, element.namespace_uri() });
        }
        try {
            content(0);
            if (!at_end())
                fail("an end tag with no element open");
        } catch (Failure const&) {
            return m_error;
        }
        return std::nullopt;
    }

    Element* first_open_or_root() const { return m_document_element; }

private:
    static std::u32string normalize_line_ends(std::u32string text)
    {
        // XML §2.11: a carriage return, alone or before a line feed, is
        // one line feed.
        if (text.find(U'\r') == std::u32string::npos)
            return text;
        std::u32string out;
        out.reserve(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == U'\r') {
                out += U'\n';
                if (i + 1 < text.size() && text[i + 1] == U'\n')
                    ++i;
            } else {
                out += text[i];
            }
        }
        return out;
    }

    // --- Reading ---

    bool at_end() const { return m_pos >= m_text.size(); }
    char32_t peek(std::size_t ahead = 0) const { return m_pos + ahead < m_text.size() ? m_text[m_pos + ahead] : U'\0'; }
    bool looking_at(std::u32string_view literal) const { return m_text.substr(m_pos, literal.size()) == literal; }
    bool take(std::u32string_view literal)
    {
        if (!looking_at(literal))
            return false;
        m_pos += literal.size();
        return true;
    }
    bool skip_space()
    {
        std::size_t const start = m_pos;
        while (!at_end() && is_space(m_text[m_pos]))
            ++m_pos;
        return m_pos != start;
    }
    void expect(std::u32string_view literal, char const* what)
    {
        if (!take(literal))
            fail(what);
    }

    [[noreturn]] void fail(std::string message)
    {
        // The place is in the document entity's text: inside an entity's
        // replacement text it is where the reference was written.
        std::size_t const at = m_entity_depth > 0 || m_in_reference ? m_reference_at : m_pos;
        std::u32string_view const whole = m_storage;
        std::size_t line = 1;
        std::size_t column = 1;
        for (std::size_t i = 0; i < at && i < whole.size(); ++i) {
            if (whole[i] == U'\n') {
                ++line;
                column = 1;
            } else {
                ++column;
            }
        }
        m_error = Error { line, column, std::move(message) };
        throw Failure {};
    }

    std::u32string name(char const* what)
    {
        if (at_end() || !is_name_start(peek()))
            fail(what);
        std::size_t const start = m_pos;
        ++m_pos;
        while (!at_end() && is_name_char(m_text[m_pos]))
            ++m_pos;
        return std::u32string(m_text.substr(start, m_pos - start));
    }

    // A quoted literal, the quotes dropped.
    std::u32string_view quoted(char const* what)
    {
        char32_t const quote = peek();
        if (quote != U'"' && quote != U'\'')
            fail(what);
        std::size_t const start = ++m_pos;
        std::size_t const end = m_text.find(quote, start);
        if (end == std::u32string_view::npos)
            fail("a quoted value is not closed");
        m_pos = end + 1;
        return m_text.substr(start, end - start);
    }

    void check_chars(std::u32string_view text)
    {
        for (char32_t const c : text) {
            if (!is_char(c))
                fail("a character that XML does not allow");
        }
    }

    // --- The prolog ---

    void document_entity()
    {
        if (looking_at(U"<?xml") && is_space(peek(5)))
            xml_declaration();
        misc();
        if (looking_at(U"<!DOCTYPE")) {
            doctype();
            misc();
        }
        if (at_end())
            fail("the document has no element");
        if (peek() != U'<' || !is_name_start(peek(1)))
            fail(peek() == U'<' ? "markup that is not allowed before the document's element" : "text before the document's element");
        content(0);
        misc();
        if (!at_end())
            fail("content after the document's element");
    }

    // Comments, processing instructions and white space.
    void misc()
    {
        for (;;) {
            skip_space();
            if (looking_at(U"<!--"))
                comment();
            else if (looking_at(U"<?"))
                processing_instruction();
            else
                return;
        }
    }

    void xml_declaration()
    {
        m_pos += 5;
        skip_space();
        expect(U"version", "an XML declaration begins with its version");
        equals();
        std::u32string_view const version = quoted("the XML version is a quoted value");
        if (version.size() < 3 || !version.starts_with(U"1.") || !std::all_of(version.begin() + 2, version.end(), [](char32_t c) { return c >= '0' && c <= '9'; }))
            fail("an XML version this parser does not read");
        bool space = skip_space();
        if (looking_at(U"encoding")) {
            if (!space)
                fail("white space is needed before the encoding declaration");
            m_pos += 8;
            equals();
            std::u32string_view const encoding = quoted("the encoding is a quoted name");
            if (encoding.empty() || !((encoding[0] >= 'a' && encoding[0] <= 'z') || (encoding[0] >= 'A' && encoding[0] <= 'Z')))
                fail("an encoding name begins with a letter");
            space = skip_space();
        }
        if (looking_at(U"standalone")) {
            if (!space)
                fail("white space is needed before the standalone declaration");
            m_pos += 10;
            equals();
            std::u32string_view const standalone = quoted("standalone is yes or no");
            if (standalone != U"yes" && standalone != U"no")
                fail("standalone is yes or no");
            skip_space();
        }
        expect(U"?>", "the XML declaration is not closed");
    }

    void equals()
    {
        skip_space();
        expect(U"=", "an equals sign was expected");
        skip_space();
    }

    void comment()
    {
        m_pos += 4;
        std::size_t const end = m_text.find(U"--", m_pos);
        if (end == std::u32string_view::npos)
            fail("a comment is not closed");
        std::u32string_view const data = m_text.substr(m_pos, end - m_pos);
        check_chars(data);
        m_pos = end + 2;
        if (peek() != U'>')
            fail("two hyphens inside a comment");
        ++m_pos;
        if (m_in_subset)
            return;
        dom::Comment* const node = m_document.create<dom::Comment>();
        node->data = to_utf8(data);
        insertion_parent().append_child(*node);
    }

    void processing_instruction()
    {
        m_pos += 2;
        std::u32string const target = name("a processing instruction needs a target");
        if (target.size() == 3 && (target[0] == 'x' || target[0] == 'X') && (target[1] == 'm' || target[1] == 'M')
            && (target[2] == 'l' || target[2] == 'L'))
            fail("an XML declaration is allowed only at the start of the document");
        std::u32string_view data;
        if (!looking_at(U"?>")) {
            if (!skip_space())
                fail("white space is needed after a processing instruction's target");
            std::size_t const end = m_text.find(U"?>", m_pos);
            if (end == std::u32string_view::npos)
                fail("a processing instruction is not closed");
            data = m_text.substr(m_pos, end - m_pos);
            m_pos = end;
        }
        check_chars(data);
        m_pos += 2;
        if (m_in_subset)
            return;
        dom::ProcessingInstruction* const node = m_document.create<dom::ProcessingInstruction>();
        node->target = to_utf8(target);
        node->data = to_utf8(data);
        insertion_parent().append_child(*node);
    }

    // --- The document type and its internal subset (§2.8, §3, §4) ---

    void external_id(std::string& public_identifier, std::string& system_identifier, bool system_optional)
    {
        if (take(U"SYSTEM")) {
            if (!skip_space())
                fail("white space is needed after SYSTEM");
            system_identifier = to_utf8(quoted("a system identifier is a quoted value"));
        } else if (take(U"PUBLIC")) {
            if (!skip_space())
                fail("white space is needed after PUBLIC");
            std::u32string_view const identifier = quoted("a public identifier is a quoted value");
            if (!std::all_of(identifier.begin(), identifier.end(), is_public_id_char))
                fail("a character that a public identifier does not allow");
            public_identifier = to_utf8(identifier);
            bool const space = skip_space();
            if (peek() == U'"' || peek() == U'\'') {
                if (!space)
                    fail("white space is needed between the identifiers");
                system_identifier = to_utf8(quoted("a system identifier is a quoted value"));
            } else if (!system_optional) {
                fail("a system identifier was expected");
            }
        }
    }

    void doctype()
    {
        m_pos += 9;
        if (!skip_space())
            fail("white space is needed after DOCTYPE");
        dom::DocumentType* const node = m_document.create<dom::DocumentType>();
        node->name = to_utf8(name("the document type needs a name"));
        bool const space = skip_space();
        if (looking_at(U"SYSTEM") || looking_at(U"PUBLIC")) {
            if (!space)
                fail("white space is needed after the document type's name");
            external_id(node->public_identifier, node->system_identifier, false);
            skip_space();
        }
        m_html_entities = has_known_entities(node->public_identifier);
        m_document.append_child(*node);
        if (take(U"[")) {
            m_in_subset = true;
            subset(0);
            m_in_subset = false;
            expect(U"]", "the internal subset is not closed");
            skip_space();
        }
        expect(U">", "the document type declaration is not closed");
    }

    // Markup declarations up to the subset's closing bracket, or to the
    // end of a parameter entity's text.
    void subset(int depth)
    {
        for (;;) {
            skip_space();
            if (at_end()) {
                if (depth == 0)
                    fail("the internal subset is not closed");
                return;
            }
            if (peek() == U']' && depth == 0)
                return;
            if (peek() == U'%') {
                ++m_pos;
                std::u32string const entity = name("a parameter entity reference needs a name");
                expect(U";", "a parameter entity reference ends with a semicolon");
                auto const found = m_parameter_entities.find(entity);
                if (found == m_parameter_entities.end() || found->second.external) {
                    // An entity that is not read: the declarations after
                    // it are not to be relied on (§5.1), and neither is
                    // any entity being undeclared.
                    m_unread_declarations = true;
                    continue;
                }
                if (depth > 16 || !m_expanding.insert(U"%" + entity).second)
                    fail("a parameter entity refers to itself");
                Saved const saved = enter(found->second.text);
                subset(depth + 1);
                leave(saved);
                m_expanding.erase(U"%" + entity);
            } else if (looking_at(U"<!--")) {
                comment();
            } else if (looking_at(U"<?")) {
                processing_instruction();
            } else if (take(U"<!ENTITY")) {
                entity_declaration();
            } else if (take(U"<!ATTLIST")) {
                attribute_list_declaration();
            } else if (looking_at(U"<!ELEMENT") || looking_at(U"<!NOTATION")) {
                skip_declaration();
            } else {
                fail("a declaration this parser does not know in the internal subset");
            }
        }
    }

    // To the `>` that closes a declaration, quoted values passed whole.
    void skip_declaration()
    {
        while (!at_end() && peek() != U'>') {
            if (peek() == U'"' || peek() == U'\'')
                quoted("a quoted value");
            else
                ++m_pos;
        }
        expect(U">", "a declaration is not closed");
    }

    // An entity's value as written becomes its replacement text (§4.5):
    // character references are replaced now, references to general
    // entities stay to be read where the entity is used.
    std::u32string entity_value(std::u32string_view literal)
    {
        std::u32string out;
        for (std::size_t i = 0; i < literal.size(); ++i) {
            char32_t const c = literal[i];
            if (c == U'%')
                fail("a parameter entity reference inside a declaration of the internal subset");
            if (c == U'&') {
                std::size_t const end = literal.find(U';', i);
                if (end == std::u32string_view::npos)
                    fail("a reference in an entity's value is not closed");
                std::u32string_view const reference = literal.substr(i + 1, end - i - 1);
                if (reference.starts_with(U"#")) {
                    out += character_reference(reference);
                } else {
                    if (reference.empty() || !is_name_start(reference[0]) || !std::all_of(reference.begin(), reference.end(), is_name_char))
                        fail("a reference in an entity's value is not a name");
                    out += U'&';
                    out += reference;
                    out += U';';
                }
                i = end;
                continue;
            }
            if (!is_char(c))
                fail("a character that XML does not allow");
            out += c;
        }
        return out;
    }

    void entity_declaration()
    {
        if (!skip_space())
            fail("white space is needed after ENTITY");
        bool parameter = false;
        if (peek() == U'%') {
            ++m_pos;
            if (!skip_space())
                fail("white space is needed after the percent sign");
            parameter = true;
        }
        std::u32string const entity_name = name("an entity needs a name");
        if (entity_name.find(U':') != std::u32string::npos)
            fail("an entity's name holds a colon");
        if (!skip_space())
            fail("white space is needed after an entity's name");
        Entity entity;
        if (peek() == U'"' || peek() == U'\'') {
            entity.text = entity_value(quoted("an entity's value is a quoted value"));
        } else if (looking_at(U"SYSTEM") || looking_at(U"PUBLIC")) {
            std::string public_identifier;
            std::string system_identifier;
            external_id(public_identifier, system_identifier, false);
            entity.external = true;
            bool const space = skip_space();
            if (looking_at(U"NDATA")) {
                if (parameter || !space)
                    fail("NDATA is not allowed here");
                m_pos += 5;
                if (!skip_space())
                    fail("white space is needed after NDATA");
                name("NDATA names a notation");
                entity.unparsed = true;
            }
        } else {
            fail("an entity's value or external identifier was expected");
        }
        skip_space();
        expect(U">", "an entity declaration is not closed");
        // The first declaration of a name binds (§4.2); nothing declared
        // after a parameter entity that was not read is used.
        if (m_unread_declarations)
            return;
        (parameter ? m_parameter_entities : m_entities).try_emplace(entity_name, std::move(entity));
    }

    void attribute_list_declaration()
    {
        if (!skip_space())
            fail("white space is needed after ATTLIST");
        std::u32string const element = name("an attribute list names an element");
        for (;;) {
            bool const space = skip_space();
            if (take(U">"))
                return;
            if (!space)
                fail("white space is needed before an attribute's name");
            AttributeDefault attribute;
            attribute.name = name("an attribute definition needs a name");
            if (!skip_space())
                fail("white space is needed after an attribute's name");
            bool tokenized = true;
            if (take(U"CDATA")) {
                tokenized = false;
            } else if (peek() == U'(') {
                enumeration();
            } else if (take(U"NOTATION")) {
                if (!skip_space())
                    fail("white space is needed after NOTATION");
                enumeration();
            } else {
                std::u32string const type = name("an attribute type was expected");
                static constexpr std::u32string_view types[] = { U"ID", U"IDREF", U"IDREFS", U"ENTITY", U"ENTITIES", U"NMTOKEN", U"NMTOKENS" };
                if (std::find(std::begin(types), std::end(types), type) == std::end(types))
                    fail("an attribute type this parser does not know");
            }
            if (!skip_space())
                fail("white space is needed after an attribute's type");
            bool has_default = true;
            if (take(U"#REQUIRED") || take(U"#IMPLIED")) {
                has_default = false;
            } else if (take(U"#FIXED")) {
                if (!skip_space())
                    fail("white space is needed after #FIXED");
            }
            if (has_default) {
                std::u32string_view const literal = quoted("an attribute's default is a quoted value");
                attribute.value = attribute_value(literal, 0);
                if (tokenized)
                    attribute.value = collapse_tokens(attribute.value);
                if (!m_unread_declarations) {
                    std::vector<AttributeDefault>& defaults = m_attribute_defaults[element];
                    // The first definition of an attribute binds (§3.3).
                    if (std::none_of(defaults.begin(), defaults.end(), [&](AttributeDefault const& known) { return known.name == attribute.name; }))
                        defaults.push_back(std::move(attribute));
                }
            }
        }
    }

    void enumeration()
    {
        expect(U"(", "an enumeration begins with a parenthesis");
        std::size_t const end = m_text.find(U')', m_pos);
        if (end == std::u32string_view::npos)
            fail("an enumeration is not closed");
        m_pos = end + 1;
    }

    // What a tokenized attribute's value is normalized to as well (§3.3.3):
    // no space at either end, single spaces between the tokens.
    static std::u32string collapse_tokens(std::u32string_view value)
    {
        std::u32string out;
        for (char32_t const c : value) {
            if (c == U' ') {
                if (!out.empty() && out.back() != U' ')
                    out += c;
            } else {
                out += c;
            }
        }
        while (!out.empty() && out.back() == U' ')
            out.pop_back();
        return out;
    }

    // --- References (§4.1) ---

    // `reference` is what stands between the ampersand and the semicolon,
    // beginning with the number sign.
    char32_t character_reference(std::u32string_view reference)
    {
        bool const hex = reference.size() > 1 && reference[1] == U'x';
        std::u32string_view const digits = reference.substr(hex ? 2 : 1);
        if (digits.empty())
            fail("a character reference names no character");
        char32_t value = 0;
        for (char32_t const c : digits) {
            char32_t digit = 0;
            if (c >= '0' && c <= '9')
                digit = c - '0';
            else if (hex && c >= 'a' && c <= 'f')
                digit = c - 'a' + 10;
            else if (hex && c >= 'A' && c <= 'F')
                digit = c - 'A' + 10;
            else
                fail("a character reference is not a number");
            value = value * (hex ? 16 : 10) + digit;
            if (value > 0x10FFFF)
                fail("a character reference names a character XML does not allow");
        }
        if (!is_char(value))
            fail("a character reference names a character XML does not allow");
        return value;
    }

    // The reference at the cursor, an ampersand: its inside, the cursor
    // moved past the semicolon.
    std::u32string_view reference_body()
    {
        std::size_t const start = m_pos + 1;
        std::size_t end = start;
        while (end < m_text.size() && (is_name_char(m_text[end]) || m_text[end] == U'#'))
            ++end;
        if (end >= m_text.size() || m_text[end] != U';' || end == start)
            fail("an ampersand that begins no reference: write &amp; for the character");
        if (m_entity_depth == 0) {
            m_reference_at = m_pos;
            m_in_reference = true;
        }
        m_pos = end + 1;
        return m_text.substr(start, end - start);
    }

    struct Resolved {
        std::optional<std::u32string> literal; // text that is not read again
        Entity const* entity = nullptr; // or an entity to read
    };

    Resolved resolve(std::u32string_view reference)
    {
        if (reference.starts_with(U"#"))
            return { std::u32string(1, character_reference(reference)), nullptr };
        if (!is_name_start(reference[0]))
            fail("an entity reference is not a name");
        if (reference == U"lt")
            return { U"<", nullptr };
        if (reference == U"gt")
            return { U">", nullptr };
        if (reference == U"amp")
            return { U"&", nullptr };
        if (reference == U"quot")
            return { U"\"", nullptr };
        if (reference == U"apos")
            return { U"'", nullptr };
        if (auto const found = m_entities.find(std::u32string(reference)); found != m_entities.end())
            return { std::nullopt, &found->second };
        if (m_html_entities) {
            if (std::optional<std::u32string> value = html_entity(reference))
                return { std::move(value), nullptr };
        }
        if (m_unread_declarations)
            return { std::u32string(), nullptr };
        fail("the entity " + to_utf8(reference) + " is not defined");
    }

    // An attribute's value normalized (§3.3.3): references replaced, each
    // white space character a space.
    std::u32string attribute_value(std::u32string_view literal, int depth)
    {
        std::u32string out;
        Saved const saved = enter_view(literal, depth > 0);
        while (!at_end()) {
            char32_t const c = peek();
            if (c == U'<')
                fail("a less-than sign inside an attribute's value: write &lt;");
            if (c == U'&') {
                std::u32string_view const reference = reference_body();
                Resolved const resolved = resolve(reference);
                if (resolved.literal) {
                    out += *resolved.literal;
                } else {
                    if (resolved.entity->external)
                        fail("an attribute's value refers to an external entity");
                    std::u32string const key(reference);
                    if (depth > 32 || !m_expanding.insert(key).second)
                        fail("the entity " + to_utf8(reference) + " refers to itself");
                    grow(resolved.entity->text.size());
                    out += attribute_value(resolved.entity->text, depth + 1);
                    m_expanding.erase(key);
                }
                continue;
            }
            if (!is_char(c))
                fail("a character that XML does not allow");
            out += is_space(c) ? U' ' : c;
            ++m_pos;
        }
        leave(saved);
        return out;
    }

    // --- Reading another text for a while: an entity's replacement text ---

    struct Saved {
        std::u32string_view text;
        std::size_t pos;
        bool entity;
    };
    Saved enter_view(std::u32string_view text, bool entity)
    {
        Saved const saved { m_text, m_pos, entity };
        m_text = text;
        m_pos = 0;
        if (entity)
            ++m_entity_depth;
        return saved;
    }
    Saved enter(std::u32string_view text) { return enter_view(text, true); }
    void leave(Saved const& saved)
    {
        m_text = saved.text;
        m_pos = saved.pos;
        if (saved.entity)
            --m_entity_depth;
    }
    // Entities that expand to more than this in all are refused: a few
    // short declarations can otherwise ask for gigabytes.
    void grow(std::size_t size)
    {
        m_expanded += size;
        if (m_expanded > (std::size_t { 32 } << 20))
            fail("the document's entities expand to too much text");
    }

    // --- Content (§3, §2.4, §2.7) ---

    Node& insertion_parent() { return m_open.empty() ? *m_root : *m_open.back().children; }

    void append_text(std::u32string_view text)
    {
        if (text.empty())
            return;
        if (m_open.empty() && !m_fragment) {
            // Outside the document's element only white space may stand,
            // and it makes no node.
            return;
        }
        Node& parent = insertion_parent();
        Node* const last = parent.last_child();
        if (last != nullptr && last == m_last_text && !m_last_text->cdata_section) {
            m_last_text->data += to_utf8(text);
            m_last_text->mark_style_data();
            return;
        }
        dom::Text* const node = m_document.create<dom::Text>();
        node->data = to_utf8(text);
        parent.append_child(*node);
        m_last_text = node;
    }

    // Reads content until the text ends or, when this is the outermost
    // call for a document, until the document's element is closed.
    // `floor` is how many elements were open when the text began: an
    // entity's text closes no element it did not open.
    void content(std::size_t floor)
    {
        for (;;) {
            if (at_end()) {
                if (m_open.size() != floor)
                    fail(m_entity_depth > 0 ? "an entity's text leaves an element open" : "the document ended inside the element " + to_utf8(m_open.back().name));
                return;
            }
            char32_t const c = peek();
            if (c == U'<') {
                char32_t const next = peek(1);
                if (next == U'/') {
                    if (m_open.size() == floor)
                        fail(m_entity_depth > 0 ? "an entity's text closes an element it did not open" : "an end tag with no element open");
                    end_tag();
                    if (m_open.empty() && !m_fragment && m_entity_depth == 0)
                        return;
                } else if (next == U'!') {
                    if (looking_at(U"<!--"))
                        comment();
                    else if (looking_at(U"<![CDATA["))
                        cdata_section();
                    else
                        fail("markup that is not allowed inside an element");
                } else if (next == U'?') {
                    processing_instruction();
                } else {
                    if (m_open.empty() && !m_fragment && m_document_element != nullptr)
                        fail("content after the document's element");
                    start_tag();
                    if (m_open.empty() && !m_fragment && m_entity_depth == 0)
                        return;
                }
            } else if (c == U'&') {
                if (m_open.empty() && !m_fragment)
                    fail("a reference outside the document's element");
                std::u32string_view const reference = reference_body();
                Resolved const resolved = resolve(reference);
                if (resolved.literal) {
                    append_text(*resolved.literal);
                } else if (resolved.entity->unparsed) {
                    fail("a reference to an unparsed entity");
                } else if (!resolved.entity->external) {
                    std::u32string const key(reference);
                    if (m_entity_depth > 32 || !m_expanding.insert(key).second)
                        fail("the entity " + to_utf8(reference) + " refers to itself");
                    grow(resolved.entity->text.size());
                    Saved const saved = enter(resolved.entity->text);
                    content(m_open.size());
                    leave(saved);
                    m_expanding.erase(key);
                }
                if (m_entity_depth == 0)
                    m_in_reference = false;
            } else {
                std::size_t end = m_pos;
                while (end < m_text.size() && m_text[end] != U'<' && m_text[end] != U'&') {
                    char32_t const here = m_text[end];
                    if (!is_char(here)) {
                        m_pos = end;
                        fail("a character that XML does not allow");
                    }
                    if (here == U'>' && end >= m_pos + 2 && m_text[end - 1] == U']' && m_text[end - 2] == U']') {
                        m_pos = end;
                        fail("]]> outside a CDATA section");
                    }
                    ++end;
                }
                std::u32string_view const text = m_text.substr(m_pos, end - m_pos);
                if (m_open.empty() && !m_fragment && !std::all_of(text.begin(), text.end(), is_space))
                    fail(m_document_element != nullptr ? "content after the document's element" : "text before the document's element");
                append_text(text);
                m_pos = end;
            }
        }
    }

    void cdata_section()
    {
        if (m_open.empty() && !m_fragment)
            fail("a CDATA section outside the document's element");
        m_pos += 9;
        std::size_t const end = m_text.find(U"]]>", m_pos);
        if (end == std::u32string_view::npos)
            fail("a CDATA section is not closed");
        std::u32string_view const data = m_text.substr(m_pos, end - m_pos);
        check_chars(data);
        m_pos = end + 3;
        dom::Text* const node = m_document.create<dom::Text>();
        node->data = to_utf8(data);
        node->cdata_section = true;
        insertion_parent().append_child(*node);
        m_last_text = nullptr;
    }

    std::optional<std::string> lookup(std::u32string_view prefix) const
    {
        for (auto binding = m_bindings.rbegin(); binding != m_bindings.rend(); ++binding) {
            if (binding->prefix == prefix)
                return binding->uri;
        }
        if (prefix == U"xml")
            return std::string(dom::ns::xml);
        return std::nullopt;
    }

    void start_tag()
    {
        ++m_pos;
        Open open;
        open.name = name("an element's name was expected");
        open.bindings = m_bindings.size();
        std::vector<RawAttribute> attributes;
        bool empty = false;
        for (;;) {
            bool const space = skip_space();
            if (take(U">"))
                break;
            if (take(U"/>")) {
                empty = true;
                break;
            }
            if (at_end())
                fail("the start tag of " + to_utf8(open.name) + " is not closed");
            if (!space)
                fail("white space is needed between attributes");
            RawAttribute attribute;
            attribute.name = name("an attribute's name was expected");
            for (RawAttribute const& earlier : attributes) {
                if (earlier.name == attribute.name)
                    fail("the attribute " + to_utf8(attribute.name) + " is written twice");
            }
            skip_space();
            if (!take(U"="))
                fail("the attribute " + to_utf8(attribute.name) + " has no value");
            skip_space();
            std::u32string_view const literal = quoted("an attribute's value is quoted");
            // The value is read in place, so an error inside it is
            // reported where it is.
            std::size_t const after = m_pos;
            Saved const saved { m_text, after, false };
            std::size_t const literal_start = after - 1 - literal.size();
            m_text = saved.text.substr(0, after - 1);
            m_pos = literal_start;
            attribute.value = attribute_value_in_place();
            leave(saved);
            attributes.push_back(std::move(attribute));
        }
        // The defaults the internal subset declared for this element.
        if (auto const defaults = m_attribute_defaults.find(open.name); defaults != m_attribute_defaults.end()) {
            for (AttributeDefault const& known : defaults->second) {
                if (std::none_of(attributes.begin(), attributes.end(), [&](RawAttribute const& written) { return written.name == known.name; }))
                    attributes.push_back({ known.name, known.value });
            }
        }
        // Namespace declarations first: they are in scope for the element
        // that writes them and for its other attributes.
        for (RawAttribute const& attribute : attributes) {
            if (attribute.name == U"xmlns") {
                std::string uri = to_utf8(attribute.value);
                if (uri == dom::ns::xml || uri == dom::ns::xmlns)
                    fail("a namespace that may not be the default namespace");
                m_bindings.push_back({ {}, std::move(uri) });
            } else if (attribute.name.starts_with(U"xmlns:")) {
                std::u32string prefix = attribute.name.substr(6);
                std::string uri = to_utf8(attribute.value);
                if (prefix.empty() || prefix.find(U':') != std::u32string::npos)
                    fail("a namespace declaration with no prefix after the colon");
                if (prefix == U"xmlns")
                    fail("the prefix xmlns may not be declared");
                if ((prefix == U"xml") != (uri == dom::ns::xml) || uri == dom::ns::xmlns)
                    fail("a namespace declaration that rebinds a reserved prefix or namespace");
                if (uri.empty())
                    fail("the prefix " + to_utf8(prefix) + " is declared with no namespace");
                m_bindings.push_back({ std::move(prefix), std::move(uri) });
            }
        }
        auto const split = [&](std::u32string const& qualified, std::u32string& prefix, std::u32string& local) {
            std::size_t const colon = qualified.find(U':');
            if (colon == std::u32string::npos) {
                prefix.clear();
                local = qualified;
                return;
            }
            prefix = qualified.substr(0, colon);
            local = qualified.substr(colon + 1);
            if (prefix.empty() || local.empty() || local.find(U':') != std::u32string::npos || !is_name_start(local[0]))
                fail("the name " + to_utf8(qualified) + " is not a qualified name");
        };
        std::u32string prefix;
        std::u32string local;
        split(open.name, prefix, local);
        std::optional<std::string> element_namespace = lookup(prefix);
        if (!element_namespace) {
            if (!prefix.empty())
                fail("the prefix " + to_utf8(prefix) + " is not bound to a namespace");
            element_namespace = std::string();
        }
        if (prefix == U"xmlns")
            fail("an element may not have the prefix xmlns");
        Element* const element = m_document.create<Element>(*element_namespace, to_utf8(local));
        element->set_prefix(to_utf8(prefix));
        std::vector<dom::Attr> made;
        made.reserve(attributes.size());
        for (RawAttribute const& attribute : attributes) {
            dom::Attr attr;
            attr.value = to_utf8(attribute.value);
            if (attribute.name == U"xmlns") {
                attr.local_name = "xmlns";
                attr.namespace_uri = std::string(dom::ns::xmlns);
            } else {
                std::u32string attribute_prefix;
                std::u32string attribute_local;
                split(attribute.name, attribute_prefix, attribute_local);
                attr.local_name = to_utf8(attribute_local);
                attr.prefix = to_utf8(attribute_prefix);
                if (attribute_prefix == U"xmlns") {
                    attr.namespace_uri = std::string(dom::ns::xmlns);
                } else if (!attribute_prefix.empty()) {
                    std::optional<std::string> const bound = lookup(attribute_prefix);
                    if (!bound)
                        fail("the prefix " + to_utf8(attribute_prefix) + " is not bound to a namespace");
                    attr.namespace_uri = *bound;
                }
            }
            for (dom::Attr const& earlier : made) {
                if (earlier.local_name == attr.local_name && earlier.namespace_uri == attr.namespace_uri)
                    fail("the attribute " + to_utf8(attribute.name) + " is written twice, under two prefixes");
            }
            made.push_back(std::move(attr));
        }
        element->attributes() = std::move(made);
        if (element->is_html("template"))
            element->set_template_content(m_document.create<dom::DocumentFragment>());
        if (m_open.empty() && !m_fragment) {
            if (m_document_element != nullptr)
                fail("content after the document's element");
            m_document_element = element;
        }
        insertion_parent().append_child(*element);
        m_last_text = nullptr;
        open.element = element;
        open.children = element->template_content() != nullptr ? element->template_content() : element;
        if (html::ScriptRunner* const runner = m_options.runner; runner != nullptr && element->is_html()) {
            std::string const& tag = element->local_name();
            if (tag == "iframe" || tag == "frame")
                runner->frame_inserted(*element);
            if (tag.find('-') != std::string::npos || tag == "form")
                runner->custom_element_inserted(*element);
            if (tag == "video" || tag == "audio" || tag == "source")
                runner->media_inserted(*element);
        }
        if (empty) {
            m_bindings.resize(open.bindings);
            closed(*element);
        } else {
            m_open.push_back(std::move(open));
        }
    }

    // An attribute value literal read where it stands in the text: the
    // view was narrowed to end at its closing quote.
    std::u32string attribute_value_in_place()
    {
        std::u32string out;
        while (!at_end()) {
            char32_t const c = peek();
            if (c == U'<')
                fail("a less-than sign inside an attribute's value: write &lt;");
            if (c == U'&') {
                std::u32string_view const reference = reference_body();
                Resolved const resolved = resolve(reference);
                if (resolved.literal) {
                    out += *resolved.literal;
                } else {
                    if (resolved.entity->external)
                        fail("an attribute's value refers to an external entity");
                    std::u32string const key(reference);
                    if (!m_expanding.insert(key).second)
                        fail("the entity " + to_utf8(reference) + " refers to itself");
                    grow(resolved.entity->text.size());
                    out += attribute_value(resolved.entity->text, 1);
                    m_expanding.erase(key);
                }
                m_in_reference = false;
                continue;
            }
            if (!is_char(c))
                fail("a character that XML does not allow");
            out += is_space(c) ? U' ' : c;
            ++m_pos;
        }
        return out;
    }

    void end_tag()
    {
        m_pos += 2;
        std::u32string const closing = name("an end tag's name was expected");
        Open const& open = m_open.back();
        if (closing != open.name)
            fail("the end tag " + to_utf8(closing) + " does not match the open element " + to_utf8(open.name));
        skip_space();
        expect(U">", "an end tag is not closed");
        Element* const element = open.element;
        m_bindings.resize(open.bindings);
        m_open.pop_back();
        m_last_text = nullptr;
        closed(*element);
    }

    // An element whose end has been read: a script runs now, the parser
    // waiting for it.
    void closed(Element& element)
    {
        if (m_options.runner != nullptr && (element.is_html("script") || element.is_svg("script")) && !m_fragment)
            m_options.runner->run_script(element);
    }

    Document& m_document;
    Options const& m_options;
    std::u32string m_storage;
    std::u32string_view m_text;
    std::size_t m_pos = 0;
    Node* m_root = nullptr;
    bool m_fragment = false;
    bool m_in_subset = false;
    bool m_html_entities = false;
    bool m_unread_declarations = false;
    int m_entity_depth = 0;
    std::size_t m_reference_at = 0;
    bool m_in_reference = false; // a reference in the document's own text is being read
    std::size_t m_expanded = 0;
    std::optional<Error> m_error;
    Element* m_document_element = nullptr;
    dom::Text* m_last_text = nullptr;
    std::vector<Open> m_open;
    std::vector<Binding> m_bindings;
    std::unordered_map<std::u32string, Entity> m_entities;
    std::unordered_map<std::u32string, Entity> m_parameter_entities;
    std::unordered_map<std::u32string, std::vector<AttributeDefault>> m_attribute_defaults;
    std::unordered_set<std::u32string> m_expanding;
};

std::string error_text(Error const& error)
{
    return "error on line " + std::to_string(error.line) + " at column " + std::to_string(error.column) + ": " + error.message;
}

dom::Text* text_node(Document& document, std::string data)
{
    dom::Text* const node = document.create<dom::Text>();
    node->data = std::move(data);
    return node;
}

Element* html_element(Document& document, std::string_view name, std::string_view style = {})
{
    Element* const element = document.create<Element>(std::string(dom::ns::html), std::string(name));
    if (!style.empty()) {
        dom::Attr attr;
        attr.local_name = "style";
        attr.value = std::string(style);
        element->attributes().push_back(std::move(attr));
    }
    return element;
}

void leave_notice(Document& document, Error const& error, OnError mode)
{
    if (mode == OnError::Keep)
        return;
    if (mode == OnError::ReplaceWithNotice) {
        while (Node* const child = document.last_child())
            child->remove();
        Element* const notice = document.create<Element>("http://www.mozilla.org/newlayout/xml/parsererror.xml", "parsererror");
        dom::Attr declaration;
        declaration.local_name = "xmlns";
        declaration.namespace_uri = std::string(dom::ns::xmlns);
        declaration.value = notice->namespace_uri();
        notice->attributes().push_back(std::move(declaration));
        notice->append_child(*text_node(document, "XML Parsing Error: " + error.message + "\nLine Number " + std::to_string(error.line)
            + ", Column " + std::to_string(error.column) + ":"));
        Element* const source = document.create<Element>(notice->namespace_uri(), "sourcetext");
        notice->append_child(*source);
        document.append_child(*notice);
        return;
    }
    Element* const notice = html_element(document, "parsererror",
        "display: block; white-space: pre; border: 2px solid #c77; padding: 0 1em 0 1em; margin: 1em; background-color: #fdd; color: black");
    dom::Attr declaration;
    declaration.local_name = "xmlns";
    declaration.namespace_uri = std::string(dom::ns::xmlns);
    declaration.value = std::string(dom::ns::html);
    notice->attributes().push_back(std::move(declaration));
    Element* const heading = html_element(document, "h3");
    heading->append_child(*text_node(document, "This page contains the following errors:"));
    notice->append_child(*heading);
    Element* const message = html_element(document, "div", "font-family:monospace;font-size:12px");
    message->append_child(*text_node(document, error_text(error) + "\n"));
    notice->append_child(*message);
    Element* const below = html_element(document, "h3");
    below->append_child(*text_node(document, "Below is a rendering of the page up to the first error."));
    notice->append_child(*below);
    Element* root = nullptr;
    for (Node* const child : document.children()) {
        if (child->is_element())
            root = static_cast<Element*>(child);
    }
    if (root == nullptr) {
        root = html_element(document, "html");
        Element* const body = html_element(document, "body");
        root->append_child(*body);
        document.append_child(*root);
        body->append_child(*notice);
        return;
    }
    root->insert_before(*notice, root->children().empty() ? nullptr : root->children().front());
}

std::string_view pseudo_attribute(std::string_view declaration, std::string_view name)
{
    std::size_t at = declaration.find(name);
    while (at != std::string_view::npos) {
        std::size_t i = at + name.size();
        while (i < declaration.size() && (declaration[i] == ' ' || declaration[i] == '\t' || declaration[i] == '\n' || declaration[i] == '\r'))
            ++i;
        if (i < declaration.size() && declaration[i] == '=') {
            ++i;
            while (i < declaration.size() && (declaration[i] == ' ' || declaration[i] == '\t' || declaration[i] == '\n' || declaration[i] == '\r'))
                ++i;
            if (i < declaration.size() && (declaration[i] == '"' || declaration[i] == '\'')) {
                std::size_t const end = declaration.find(declaration[i], i + 1);
                if (end != std::string_view::npos)
                    return declaration.substr(i + 1, end - i - 1);
            }
            return {};
        }
        at = declaration.find(name, at + 1);
    }
    return {};
}

}

std::u32string decode(std::string_view bytes, std::string_view charset)
{
    auto const byte = [&](std::size_t i) { return i < bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0u; };
    if (bytes.size() >= 3 && byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF)
        return html::decode(bytes.substr(3), html::Encoding::Utf8);
    if (bytes.size() >= 2 && byte(0) == 0xFF && byte(1) == 0xFE)
        return html::decode(bytes.substr(2), html::Encoding::Utf16Le);
    if (bytes.size() >= 2 && byte(0) == 0xFE && byte(1) == 0xFF)
        return html::decode(bytes.substr(2), html::Encoding::Utf16Be);
    if (!charset.empty()) {
        if (std::optional<html::Encoding> const named = text_encoding_from_label(charset))
            return html::decode(bytes, *named == html::Encoding::XUserDefined ? html::Encoding::Windows1252 : *named);
    }
    // No mark: "<?" in 16-bit units says which way round they are.
    if (bytes.size() >= 4 && byte(0) == 0x3C && byte(1) == 0 && byte(2) == 0x3F && byte(3) == 0)
        return html::decode(bytes, html::Encoding::Utf16Le);
    if (bytes.size() >= 4 && byte(0) == 0 && byte(1) == 0x3C && byte(2) == 0 && byte(3) == 0x3F)
        return html::decode(bytes, html::Encoding::Utf16Be);
    if (bytes.starts_with("<?xml")) {
        std::size_t const end = bytes.find("?>");
        if (end != std::string_view::npos) {
            std::string_view const label = pseudo_attribute(bytes.substr(0, end), "encoding");
            if (std::optional<html::Encoding> const named = text_encoding_from_label(label)) {
                // A 16-bit encoding named in bytes that read as ASCII is
                // not what the bytes are in.
                if (*named != html::Encoding::Utf16Le && *named != html::Encoding::Utf16Be)
                    return html::decode(bytes, *named == html::Encoding::XUserDefined ? html::Encoding::Windows1252 : *named);
            }
        }
    }
    return html::decode(bytes, html::Encoding::Utf8);
}

std::optional<Error> parse_into(dom::Document& document, std::u32string text, Options const& options)
{
    document.xml = true;
    Parser parser(document, options);
    std::optional<Error> error = parser.parse_document(std::move(text));
    if (error)
        leave_notice(document, *error, options.on_error);
    return error;
}

std::optional<Error> parse_bytes_into(dom::Document& document, std::string_view bytes, Options const& options, std::string_view charset)
{
    return parse_into(document, decode(bytes, charset), options);
}

std::optional<Error> parse_fragment_into(dom::Document& document, dom::Node& into, dom::Element const* context, std::u32string text)
{
    // Read into a fragment of its own first, so that an error leaves
    // `into` as it was.
    dom::DocumentFragment* const holder = document.create<dom::DocumentFragment>();
    Options const options;
    Parser parser(document, options);
    if (std::optional<Error> error = parser.parse_fragment(*holder, context, std::move(text)))
        return error;
    while (!holder->children().empty())
        into.append_child(*holder->children().front());
    return std::nullopt;
}

namespace {

std::string lowered_essence(std::string_view content_type)
{
    std::string_view essence = content_type.substr(0, content_type.find(';'));
    while (!essence.empty() && (essence.front() == ' ' || essence.front() == '\t'))
        essence.remove_prefix(1);
    while (!essence.empty() && (essence.back() == ' ' || essence.back() == '\t'))
        essence.remove_suffix(1);
    std::string out(essence);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// The charset parameter of a content type, as written; empty for none.
std::string_view charset_of(std::string_view content_type)
{
    std::size_t at = content_type.find(';');
    while (at != std::string_view::npos) {
        std::string_view rest = content_type.substr(at + 1);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
            rest.remove_prefix(1);
        if (rest.size() > 8) {
            std::string name(rest.substr(0, 8));
            for (char& c : name) {
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            }
            if (name == "charset=") {
                std::string_view value = rest.substr(8, rest.substr(8).find(';'));
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                    value = value.substr(1, value.size() - 2);
                return value;
            }
        }
        at = content_type.find(';', at + 1);
    }
    return {};
}

}

bool is_xml_type(std::string_view content_type)
{
    std::string const essence = lowered_essence(content_type);
    return essence == "text/xml" || essence == "application/xml" || essence.ends_with("+xml");
}

void parse_document_of_type(dom::Document& document, std::string_view bytes, std::string_view content_type, html::ScriptRunner* runner, html::EncodingHints hints)
{
    if (!is_xml_type(content_type)) {
        hints.charset = charset_of(content_type);
        html::parse_document_bytes_into(document, bytes, runner, hints);
        return;
    }
    document.content_type = lowered_essence(content_type);
    Options options;
    options.runner = runner;
    (void)parse_bytes_into(document, bytes, options, charset_of(content_type));
}

bool is_name(std::string_view utf8)
{
    std::u32string const text = decode_utf8(utf8);
    return !text.empty() && is_name_start(text[0]) && std::all_of(text.begin(), text.end(), is_name_char);
}

bool is_qualified_name(std::string_view utf8)
{
    std::u32string const text = decode_utf8(utf8);
    if (text.empty() || !is_name_start(text[0]) || !std::all_of(text.begin(), text.end(), is_name_char))
        return false;
    std::size_t const colon = text.find(U':');
    if (colon == std::u32string::npos)
        return true;
    return colon > 0 && colon + 1 < text.size() && text.find(U':', colon + 1) == std::u32string::npos && is_name_start(text[colon + 1]);
}

}
