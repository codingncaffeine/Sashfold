#include "html/DocumentBase.h"

#include "dom/Dom.h"
#include "html/Encoding.h"

#include <optional>
#include <vector>

namespace sashfold::html {

TextEncoding query_encoding_of(dom::Document const& document)
{
    if (document.encoding == "UTF-8")
        return TextEncoding::Utf8;
    return output_encoding(text_encoding_from_label(document.encoding).value_or(TextEncoding::Utf8));
}

EncodingHints encoding_hints_of(net::Url const& url)
{
    EncodingHints hints;
    hints.web = url.scheme == "http" || url.scheme == "https";
    if (hints.web && url.host_kind == net::Url::HostKind::Domain)
        hints.domain = url.host.substr(url.host.rfind('.') + 1);
    return hints;
}

net::Url document_base_url(dom::Document const& document, net::Url const& given)
{
    net::Url fallback = given;
    fallback.query_encoding = query_encoding_of(document);
    // Most documents never held a base element: nothing to look for.
    if (!document.may_have_base())
        return fallback;
    std::vector<dom::Node const*> pending { &document };
    while (!pending.empty()) {
        dom::Node const* const node = pending.back();
        pending.pop_back();
        if (node->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*node);
            if (element.is_html("base")) {
                if (dom::Attr const* const href = element.find_attribute("href")) {
                    std::optional<net::Url> const url = net::parse_url(href->value, &fallback);
                    if (!url || url->scheme == "data" || url->scheme == "javascript")
                        return fallback;
                    net::Url base = *url;
                    base.query_encoding = fallback.query_encoding;
                    return base;
                }
            }
        }
        // Tree order: the first child is looked at next.
        std::vector<dom::Node*> const& children = node->children();
        for (auto child = children.rbegin(); child != children.rend(); ++child)
            pending.push_back(*child);
    }
    return fallback;
}

}
