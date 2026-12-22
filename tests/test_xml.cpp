#include "Test.h"

#include "dom/Dom.h"
#include "xml/Parser.h"

#include <string>
#include <string_view>

// The XML parser: what a well-formed document becomes, what is refused and
// where, the encodings, and what a failed parse leaves behind.

using namespace sashfold;

namespace {

std::string short_namespace(std::string const& uri)
{
    if (uri == dom::ns::html)
        return "html";
    if (uri == dom::ns::svg)
        return "svg";
    if (uri == dom::ns::xlink)
        return "xlink";
    if (uri == dom::ns::xml)
        return "xml";
    if (uri == dom::ns::xmlns)
        return "xmlns";
    return uri;
}

// The tree on one line: elements as <{namespace}prefix:local @{namespace}name="value">…</>,
// text in quotes, CDATA as [[…]], comments as <!--…-->, instructions as <?target data?>.
void dump(dom::Node const& node, std::string& out)
{
    switch (node.type()) {
    case dom::NodeType::Element: {
        auto const& element = static_cast<dom::Element const&>(node);
        out += "<{" + short_namespace(element.namespace_uri()) + "}" + element.qualified_name();
        for (dom::Attr const& attribute : element.attributes())
            out += " @{" + short_namespace(attribute.namespace_uri) + "}" + attribute.qualified_name() + "=\"" + attribute.value + "\"";
        out += ">";
        if (dom::Node const* const content = element.template_content()) {
            out += "(template:";
            for (dom::Node const* const child : content->children())
                dump(*child, out);
            out += ")";
        }
        for (dom::Node const* const child : node.children())
            dump(*child, out);
        out += "</>";
        break;
    }
    case dom::NodeType::Text: {
        auto const& text = static_cast<dom::Text const&>(node);
        out += text.cdata_section ? "[[" + text.data + "]]" : "'" + text.data + "'";
        break;
    }
    case dom::NodeType::Comment:
        out += "<!--" + static_cast<dom::Comment const&>(node).data + "-->";
        break;
    case dom::NodeType::ProcessingInstruction: {
        auto const& instruction = static_cast<dom::ProcessingInstruction const&>(node);
        out += "<?" + instruction.target + " " + instruction.data + "?>";
        break;
    }
    case dom::NodeType::DocumentType: {
        auto const& type = static_cast<dom::DocumentType const&>(node);
        out += "<!DOCTYPE " + type.name + " \"" + type.public_identifier + "\" \"" + type.system_identifier + "\">";
        break;
    }
    default:
        for (dom::Node const* const child : node.children())
            dump(*child, out);
    }
}

std::string parsed(std::string_view text)
{
    dom::Document document;
    xml::Options options;
    options.on_error = xml::OnError::Keep;
    std::optional<xml::Error> const error = xml::parse_bytes_into(document, text, options);
    std::string out;
    dump(document, out);
    if (error)
        out += " ERROR " + std::to_string(error->line) + ":" + std::to_string(error->column);
    return out;
}

// Where a document that is not well formed stops: "line:column", or "ok".
std::string refused(std::string_view text)
{
    dom::Document document;
    xml::Options options;
    options.on_error = xml::OnError::Keep;
    std::optional<xml::Error> const error = xml::parse_bytes_into(document, text, options);
    return error ? std::to_string(error->line) + ":" + std::to_string(error->column) : "ok";
}

void test_documents()
{
    CHECK_EQ(parsed("<a/>"), "<{}a></>");
    CHECK_EQ(parsed("<?xml version=\"1.0\" encoding=\"UTF-8\" standalone='yes'?>\n<a>text</a>\n"), "<{}a>'text'</>");
    CHECK_EQ(parsed("<a b='1' c=\"2\"><d/>x<e>y</e>z</a>"), "<{}a @{}b=\"1\" @{}c=\"2\"><{}d></>'x'<{}e>'y'</>'z'</>");
    // The prolog and what follows the element: comments and instructions, no text.
    CHECK_EQ(parsed("<!-- one --><?style href='a.css'?>\n<a/>\n<!--two--><?end?>"), "<!-- one --><?style href='a.css'?><{}a></><!--two--><?end ?>");
    CHECK_EQ(parsed("<!DOCTYPE html PUBLIC \"-//W3C//DTD XHTML 1.0 Strict//EN\" \"http://www.w3.org/TR/xhtml1/DTD/xhtml1-strict.dtd\"><html xmlns=\"http://www.w3.org/1999/xhtml\"><p>a&nbsp;b&eacute;</p></html>"),
        "<!DOCTYPE html \"-//W3C//DTD XHTML 1.0 Strict//EN\" \"http://www.w3.org/TR/xhtml1/DTD/xhtml1-strict.dtd\"><{html}html @{xmlns}xmlns=\"http://www.w3.org/1999/xhtml\"><{html}p>'a\xC2\xA0"
        "b\xC3\xA9'</></>");
    CHECK_EQ(parsed("<!DOCTYPE a SYSTEM 'a.dtd'><a/>"), "<!DOCTYPE a \"\" \"a.dtd\"><{}a></>");
    CHECK_EQ(parsed("<!DOCTYPE a><a/>"), "<!DOCTYPE a \"\" \"\"><{}a></>");
}

void test_namespaces()
{
    CHECK_EQ(parsed("<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'><use xlink:href='#a'/></svg>"),
        "<{svg}svg @{xmlns}xmlns=\"http://www.w3.org/2000/svg\" @{xmlns}xmlns:xlink=\"http://www.w3.org/1999/xlink\"><{svg}use @{xlink}xlink:href=\"#a\"></></>");
    // A prefix on the element, an inner default that ends with its element, and no namespace taken back.
    CHECK_EQ(parsed("<h:a xmlns:h='http://www.w3.org/1999/xhtml'><b xmlns='urn:x'><c/></b><d/><e xmlns='urn:y'><f xmlns=''/></e></h:a>"),
        "<{html}h:a @{xmlns}xmlns:h=\"http://www.w3.org/1999/xhtml\"><{urn:x}b @{xmlns}xmlns=\"urn:x\"><{urn:x}c></></><{}d></><{urn:y}e @{xmlns}xmlns=\"urn:y\"><{}f @{xmlns}xmlns=\"\"></></></>");
    // An attribute with no prefix is in no namespace, whatever the default is; xml: is always bound.
    CHECK_EQ(parsed("<a xmlns='urn:x' b='1' xml:lang='en' xml:space='preserve'/>"),
        "<{urn:x}a @{xmlns}xmlns=\"urn:x\" @{}b=\"1\" @{xml}xml:lang=\"en\" @{xml}xml:space=\"preserve\"></>");
    // A declaration is in scope for the attributes written before it.
    CHECK_EQ(parsed("<a p:b='1' xmlns:p='urn:p'/>"), "<{}a @{urn:p}p:b=\"1\" @{xmlns}xmlns:p=\"urn:p\"></>");
    CHECK_EQ(refused("<p:a/>"), "1:7");
    CHECK_EQ(refused("<a p:b='1'/>"), "1:13");
    CHECK_EQ(refused("<a xmlns:p='urn:p' xmlns:q='urn:p' p:b='1' q:b='2'/>"), "1:53");
    CHECK_EQ(refused("<a xmlns:p=''/>"), "1:16");
    CHECK_EQ(refused("<a xmlns:xmlns='urn:x'/>"), "1:25");
    CHECK_EQ(refused("<a xmlns:xml='urn:x'/>"), "1:23");
    CHECK_EQ(refused("<a:b:c xmlns:a='urn:a'/>"), "1:25");
}

void test_content()
{
    CHECK_EQ(parsed("<a>&lt;&gt;&amp;&quot;&apos;&#65;&#x42;&#x1F600;</a>"), "<{}a>'<>&\"'AB\xF0\x9F\x98\x80'</>");
    CHECK_EQ(parsed("<a>x<![CDATA[<b>&amp;]]>y</a>"), "<{}a>'x'[[<b>&amp;]]'y'</>");
    CHECK_EQ(parsed("<a><![CDATA[]]></a>"), "<{}a>[[]]</>");
    CHECK_EQ(parsed("<a><!-- c - d --><?pi?><?pi  data ?></a>"), "<{}a><!-- c - d --><?pi ?><?pi data ?></>");
    // Line ends become line feeds; in an attribute every white space character is a space,
    // one written as a reference stays what it is.
    CHECK_EQ(parsed("<a b='1\r\n2\t3\r4&#10;5&#9;6'>x\r\ny\rz</a>"), "<{}a @{}b=\"1 2 3 4\n5\t6\">'x\ny\nz'</>");
    CHECK_EQ(parsed("<a b='&lt;&amp;&#38;' c=\"'\" d='\"'/>"), "<{}a @{}b=\"<&&\" @{}c=\"'\" @{}d=\"\"\"></>");
    // A template's children are its contents.
    CHECK_EQ(parsed("<template xmlns='http://www.w3.org/1999/xhtml'><p>x</p></template>"),
        "<{html}template @{xmlns}xmlns=\"http://www.w3.org/1999/xhtml\">(template:<{html}p>'x'</>)</>");
}

void test_entities()
{
    CHECK_EQ(parsed("<!DOCTYPE a [<!ENTITY e 'one'><!ENTITY f \"&e; &#38;#38; two\">]><a b='&f;'>&f;</a>"),
        "<!DOCTYPE a \"\" \"\"><{}a @{}b=\"one & two\">'one & two'</>");
    // An entity's text is read as content: it may hold elements.
    CHECK_EQ(parsed("<!DOCTYPE a [<!ENTITY e '<b>x</b>y'>]><a>&e;&e;</a>"), "<!DOCTYPE a \"\" \"\"><{}a><{}b>'x'</>'y'<{}b>'x'</>'y'</>");
    // The first declaration binds; a parameter entity holds declarations.
    CHECK_EQ(parsed("<!DOCTYPE a [<!ENTITY e '1'><!ENTITY e '2'><!ENTITY % p \"<!ENTITY g '3'>\">%p;]><a>&e;&g;</a>"), "<!DOCTYPE a \"\" \"\"><{}a>'13'</>");
    // Defaults from an attribute list, a namespace declaration among them.
    CHECK_EQ(parsed("<!DOCTYPE s [<!ATTLIST s xmlns CDATA #FIXED 'http://www.w3.org/2000/svg' v (a|b) 'a' w NMTOKENS ' x  y ' r CDATA #REQUIRED i ID #IMPLIED>]><s v='b'/>"),
        "<!DOCTYPE s \"\" \"\"><{svg}s @{}v=\"b\" @{xmlns}xmlns=\"http://www.w3.org/2000/svg\" @{}w=\"x y\"></>");
    // What the subset may also hold and nothing is made of.
    CHECK_EQ(parsed("<!DOCTYPE a [ <!ELEMENT a (#PCDATA|b)*> <!NOTATION n SYSTEM 'n'> <!-- c --> <?pi x?> <!ENTITY u SYSTEM 'u.png' NDATA n> ]><a/>"), "<!DOCTYPE a \"\" \"\"><{}a></>");
    // An external entity is not read: a reference to it gives nothing.
    CHECK_EQ(parsed("<!DOCTYPE a [<!ENTITY x SYSTEM 'x.xml'>]><a>1&x;2</a>"), "<!DOCTYPE a \"\" \"\"><{}a>'12'</>");
    // After a parameter entity that was not read, an entity may be declared where we cannot see.
    CHECK_EQ(parsed("<!DOCTYPE a [<!ENTITY % x SYSTEM 'x.dtd'>%x;]><a>1&unknown;2</a>"), "<!DOCTYPE a \"\" \"\"><{}a>'12'</>");
    // A character reference in an entity's value is replaced when the entity is declared, so an
    // ampersand written that way is read again where the entity is used (XML appendix D).
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY e 'a &#38; b'>]><a>&e;</a>"), "1:42");
    CHECK_EQ(refused("<a>&nbsp;</a>"), "1:4");
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY e '&e;'>]><a>&e;</a>"), "1:36");
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY e '&f;'><!ENTITY f '&e;'>]><a b='&e;'/>"), "1:56");
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY e '<b>'>]><a>&e;</b></a>"), "1:36");
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY e '</a>'>]><a>&e;"), "1:37");
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY e 'x<y'>]><a b='&e;'/>"), "1:39");
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY x SYSTEM 'x.xml'>]><a b='&x;'/>"), "1:48");
    // A few declarations that would grow without end.
    CHECK_EQ(refused("<!DOCTYPE a [<!ENTITY a0 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'>"
                     "<!ENTITY a1 '&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;&a0;'><!ENTITY a2 '&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;&a1;'>"
                     "<!ENTITY a3 '&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;&a2;'><!ENTITY a4 '&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;&a3;'>"
                     "<!ENTITY a5 '&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;&a4;'>]>\n<a>&a5;&a5;&a5;&a5;</a>").substr(0, 2),
        "2:");
}

void test_refusals()
{
    CHECK_EQ(refused("<a></a>"), "ok");
    CHECK_EQ(refused(""), "1:1");
    CHECK_EQ(refused("   \n"), "2:1");
    CHECK_EQ(refused("text<a/>"), "1:1");
    CHECK_EQ(refused("<a>"), "1:4");
    CHECK_EQ(refused("<a></b>"), "1:7");
    CHECK_EQ(refused("<a/><b/>"), "1:5");
    CHECK_EQ(refused("<a/>text"), "1:5");
    CHECK_EQ(refused("<a b=1/>"), "1:6");
    CHECK_EQ(refused("<a b/>"), "1:5");
    CHECK_EQ(refused("<a b='1' b='2'/>"), "1:11");
    CHECK_EQ(refused("<a b='1'c='2'/>"), "1:9");
    CHECK_EQ(refused("<a b='<'/>"), "1:7");
    CHECK_EQ(refused("<a>&</a>"), "1:4");
    CHECK_EQ(refused("<a>&amp</a>"), "1:4");
    CHECK_EQ(refused("<a>&#0;</a>"), "1:4");
    CHECK_EQ(refused("<a>&#xD800;</a>"), "1:4");
    CHECK_EQ(refused("<a>]]></a>"), "1:6");
    CHECK_EQ(refused("<a><!-- a -- b --></a>"), "1:13");
    CHECK_EQ(refused("<a><?xml version='1.0'?></a>"), "1:9");
    CHECK_EQ(refused("\n<?xml version='1.0'?><a/>"), "2:6");
    CHECK_EQ(refused("<?xml version='2.0'?><a/>"), "1:20");
    CHECK_EQ(refused("<a>\x01</a>"), "1:4");
    CHECK_EQ(refused("<a><![CDATA[x</a>"), "1:13");
    CHECK_EQ(refused("<a>\n  <b>\n  </c>\n</a>"), "3:6");
    CHECK_EQ(refused("<1a/>"), "1:1");
    CHECK_EQ(refused("<!DOCTYPE a><!DOCTYPE a><a/>"), "1:13");
    CHECK_EQ(refused("<a><!DOCTYPE a></a>"), "1:4");
    // What was read before the error stays.
    CHECK_EQ(parsed("<a><b>x</b><c></a>"), "<{}a><{}b>'x'</><{}c></></> ERROR 1:18");
}

void test_encodings()
{
    using namespace std::string_view_literals;
    CHECK_EQ(parsed("\xEF\xBB\xBF<a>\xC3\xA9</a>"), "<{}a>'\xC3\xA9'</>");
    CHECK_EQ(parsed("<?xml version='1.0' encoding='iso-8859-1'?><a>\xE9</a>"), "<{}a>'\xC3\xA9'</>");
    CHECK_EQ(parsed("\xFF\xFE<\0a\0>\0\xE9\0<\0/\0a\0>\0"sv), "<{}a>'\xC3\xA9'</>");
    CHECK_EQ(parsed("\xFE\xFF\0<\0a\0>\0\xE9\0<\0/\0a\0>"sv), "<{}a>'\xC3\xA9'</>");
    CHECK_EQ(parsed("<\0?\0x\0m\0l\0 \0v\0e\0r\0s\0i\0o\0n\0=\0'\0001\0.\0000\0'\0?\0>\0<\0a\0/\0>\0"sv), "<{}a></>");
    // What the transport named comes before the declaration.
    {
        dom::Document document;
        CHECK(!xml::parse_bytes_into(document, "<?xml version='1.0' encoding='utf-8'?><a>\xE9</a>", {}, "windows-1252"));
        std::string out;
        dump(document, out);
        CHECK_EQ(out, "<{}a>'\xC3\xA9'</>");
    }
}

void test_notices()
{
    {
        dom::Document document;
        xml::Options options;
        options.on_error = xml::OnError::ReplaceWithNotice;
        std::optional<xml::Error> const error = xml::parse_bytes_into(document, "<a><b></a>", options);
        CHECK(error.has_value());
        CHECK_EQ(document.children().size(), std::size_t { 1 });
        auto const& root = static_cast<dom::Element const&>(*document.children().front());
        CHECK_EQ(root.local_name(), std::string("parsererror"));
        CHECK_EQ(root.namespace_uri(), std::string("http://www.mozilla.org/newlayout/xml/parsererror.xml"));
    }
    {
        dom::Document document;
        std::optional<xml::Error> const error = xml::parse_bytes_into(document, "<a><b>kept</b><c></a>");
        CHECK(error.has_value());
        std::string out;
        dump(document, out);
        CHECK(out.starts_with("<{}a><{html}parsererror "));
        CHECK(out.find("error on line 1 at column 21") != std::string::npos);
        CHECK(out.ends_with("<{}b>'kept'</><{}c></></>"));
    }
    {
        dom::Document document;
        CHECK(xml::parse_bytes_into(document, "not xml").has_value());
        std::string out;
        dump(document, out);
        CHECK(out.starts_with("<{html}html><{html}body><{html}parsererror "));
    }
}

void test_fragments()
{
    dom::Document document;
    CHECK(!xml::parse_bytes_into(document, "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://www.w3.org/1999/xlink'><g/></svg>"));
    auto& root = static_cast<dom::Element&>(*document.children().front());
    auto& g = static_cast<dom::Element&>(*root.children().front());
    CHECK(!xml::parse_fragment_into(document, g, &g, U"<rect x:href='#a'/>text<![CDATA[c]]>"));
    std::string out;
    dump(g, out);
    CHECK_EQ(out, "<{svg}g><{svg}rect @{xlink}x:href=\"#a\"></>'text'[[c]]</>");
    // An error appends nothing.
    CHECK(xml::parse_fragment_into(document, g, &g, U"<a><b></a>").has_value());
    CHECK(xml::parse_fragment_into(document, g, &g, U"</g>").has_value());
    CHECK(xml::parse_fragment_into(document, g, &g, U"<y:a/>").has_value());
    out.clear();
    dump(g, out);
    CHECK_EQ(out, "<{svg}g><{svg}rect @{xlink}x:href=\"#a\"></>'text'[[c]]</>");
    // An element made by script has its namespace without declaring it.
    dom::Element* const made = document.create<dom::Element>(std::string(dom::ns::html), "div");
    CHECK(!xml::parse_fragment_into(document, *made, made, U"<p/>"));
    out.clear();
    dump(*made, out);
    CHECK_EQ(out, "<{html}div><{html}p></></>");
}

void test_names()
{
    CHECK(xml::is_name("a"));
    CHECK(xml::is_name("a:b:c"));
    CHECK(xml::is_name("_a-b.c9"));
    CHECK(xml::is_name("\xC3\xA9t\xC3\xA9"));
    CHECK(!xml::is_name(""));
    CHECK(!xml::is_name("9a"));
    CHECK(!xml::is_name("a b"));
    CHECK(xml::is_qualified_name("a:b"));
    CHECK(xml::is_qualified_name("a"));
    CHECK(!xml::is_qualified_name("a:b:c"));
    CHECK(!xml::is_qualified_name(":a"));
    CHECK(!xml::is_qualified_name("a:"));
    CHECK(!xml::is_qualified_name("a:9"));
}

// A script runner that only notes what it was told of.
class Noting final : public html::ScriptRunner {
public:
    void run_script(dom::Element&, html::TreeBuilder&) override { }
    void run_script(dom::Element& script) override
    {
        // The script's own content has been read, and nothing after it.
        std::string seen;
        dump(script.document(), seen);
        told.push_back(seen);
    }
    std::vector<std::string> told;
};

void test_scripts()
{
    Noting noting;
    dom::Document document;
    xml::Options options;
    options.runner = &noting;
    CHECK(!xml::parse_bytes_into(document, "<svg xmlns='http://www.w3.org/2000/svg' xmlns:h='http://www.w3.org/1999/xhtml'><script>a</script><h:script src='b'/><x:script xmlns:x='urn:other'/><g/></svg>", options));
    CHECK_EQ(noting.told.size(), std::size_t { 2 });
    if (noting.told.size() == 2) {
        CHECK(noting.told[0].ends_with("<{svg}script>'a'</></>"));
        CHECK(noting.told[1].ends_with("<{html}h:script @{}src=\"b\"></></>"));
    }
}

} // namespace

int main()
{
    test_documents();
    test_namespaces();
    test_content();
    test_entities();
    test_refusals();
    test_encodings();
    test_notices();
    test_fragments();
    test_names();
    test_scripts();
    return sashfold::test::report("xml");
}
