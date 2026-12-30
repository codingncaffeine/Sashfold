#pragma once

// An XML parser (XML 1.0 fifth edition, Namespaces in XML 1.0 third
// edition): a document's bytes or text into a DOM tree — elements with
// their namespaces and prefixes, CDATA sections, comments, processing
// instructions, the document type — with the internal subset read for the
// entities and the attribute defaults it declares. It validates nothing
// and fetches nothing: an external subset or entity is never read, though
// the entity sets of the XHTML and MathML document types are known by
// their public identifiers, as HTML §14.2 asks of an XML parser.
//
// A document that is not well formed stops being read at its first error.
// What that leaves is said by Options::on_error.

#include "dom/Dom.h"
#include "html/TreeBuilder.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace sashfold::xml {

struct Error {
    std::size_t line = 0; // both from 1
    std::size_t column = 0;
    std::string message;
};

// What a document that is not well formed becomes.
enum class OnError {
    // The tree read up to the error stays, and a <parsererror> element
    // saying what was wrong is put first in the document element (or is
    // the document's only content when the error came before any element):
    // what a reader navigating to a broken page is shown.
    KeepWithNotice,
    // Nothing but a <parsererror> document element in the namespace
    // "http://www.mozilla.org/newlayout/xml/parsererror.xml": what a script
    // that asked for a document is given (DOMParser).
    ReplaceWithNotice,
    // The tree read up to the error stays as it is.
    Keep,
};

struct Options {
    // Told of each script element (HTML's or SVG's) when its end tag has
    // been read, the parser waiting; and of frames, custom elements and
    // media elements as they are put in the tree. With a runner, scripting
    // is on.
    html::ScriptRunner* runner = nullptr;
    OnError on_error = OnError::KeepWithNotice;
};

// The character encoding of an XML entity's bytes (XML §4.3.3 and
// appendix F): a byte-order mark first, then the encoding declaration,
// then UTF-8; `charset`, when the transport named one, comes before the
// declaration. The text, without the mark.
std::u32string decode(std::string_view bytes, std::string_view charset = {});

// Parses a whole document into `document`, which the caller made empty.
// The error, when the text was not well formed.
std::optional<Error> parse_into(dom::Document& document, std::u32string text, Options const& options = {});
std::optional<Error> parse_bytes_into(dom::Document& document, std::string_view bytes, Options const& options = {},
    std::string_view charset = {});

// Parses markup as the content of `context` (the XML fragment parsing
// algorithm, HTML §14.4): the namespace declarations in scope at the
// element are in scope for the markup. The nodes are appended to `into`,
// which belongs to `document`; on an error nothing is appended.
std::optional<Error> parse_fragment_into(dom::Document& document, dom::Node& into, dom::Element const* context,
    std::u32string text);

// Whether a content type is an XML one (MIME Sniffing §4.6): text/xml,
// application/xml, or a subtype ending in +xml — image/svg+xml and
// application/xhtml+xml among them. Parameters are passed over.
bool is_xml_type(std::string_view content_type);

// A response's bytes parsed into the document by the parser its type asks
// for: this one for an XML type (the charset the type names coming before
// the document's own declaration), HTML's for every other.
void parse_document_of_type(dom::Document& document, std::string_view bytes, std::string_view content_type,
    html::ScriptRunner* runner = nullptr, html::EncodingHints hints = {});

// Whether a string is a Name, and a QName with at most one colon between
// two names (XML §2.3, Namespaces §4).
bool is_name(std::string_view utf8);
bool is_qualified_name(std::string_view utf8);

}
