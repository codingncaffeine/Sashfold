#include "css/Stylesheets.h"

#include "core/Ascii.h"
#include "core/Unicode.h"
#include "css/Parser.h"
#include "css/StyleResolver.h"
#include "css/Tokenizer.h"
#include "dom/Dom.h"
#include "html/DocumentBase.h"
#include "html/Encoding.h"
#include "text/FontManager.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::css {

namespace {

std::mutex page_preferences_mutex;
PagePreferences page_preferences_now;
std::uint64_t page_preferences_count = 0;

}

PagePreferences page_preferences()
{
    std::lock_guard<std::mutex> const lock(page_preferences_mutex);
    return page_preferences_now;
}

bool set_page_preferences(PagePreferences const& preferences)
{
    std::lock_guard<std::mutex> const lock(page_preferences_mutex);
    if (page_preferences_now == preferences)
        return false;
    page_preferences_now = preferences;
    ++page_preferences_count;
    return true;
}

std::uint64_t page_preferences_changes()
{
    std::lock_guard<std::mutex> const lock(page_preferences_mutex);
    return page_preferences_count;
}

namespace {

constexpr int max_import_depth = 4;
constexpr std::size_t max_sheets = 64;

std::string lowercased(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char const c : text)
        out += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

// Whitespace- and comma-separated tokens, lowercased.
std::vector<std::string> tokens_of(std::string_view text)
{
    std::vector<std::string> out;
    std::string current;
    for (char const c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == ',') {
            if (!current.empty())
                out.push_back(lowercased(current));
            current.clear();
            if (c == ',')
                out.push_back(",");
        } else {
            current += c;
        }
    }
    if (!current.empty())
        out.push_back(lowercased(current));
    return out;
}

// The charset parameter of a Content-Type value, unquoted; empty when none.
std::string charset_parameter(std::string_view content_type)
{
    std::string const lower = lowercased(content_type);
    std::size_t at = lower.find("charset=");
    if (at == std::string::npos)
        return {};
    at += 8;
    std::size_t end = at;
    while (end < lower.size() && lower[end] != ';' && lower[end] != ' ' && lower[end] != '\t')
        ++end;
    std::string value = lower.substr(at, end - at);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
        value = value.substr(1, value.size() - 2);
    return value;
}

std::string attribute(dom::Element const& element, char const* name)
{
    dom::Attr const* attr = element.find_attribute(name);
    return attr ? attr->value : std::string();
}

struct Collector {
    SheetFetcher const& fetch;
    std::vector<SheetSource>& out;
    MediaContext const& media;
    InlineSheetCheck const& check;
    std::vector<LinkSheetOutcome>* links;
    std::map<std::string, std::optional<std::string>> fetched_texts; // each sheet asked for, and what came
    std::vector<std::string> importing; // the sheets whose imports are being followed
    int anonymous_layers = 0; // the anonymous layers imports have opened so far
    std::string_view page_encoding {}; // the document's
    dom::Node const* owner = nullptr; // the style or link element whose sheets are being added

    // Whether the sheet came with every sheet it imports, or nothing when
    // it was not asked for. `layer` is the cascade layer an @import put it
    // in, dotted, and `scopes` the scopes imports put it in. A sheet
    // imported in two places is in the cascade twice (css-cascade-5 §2.2),
    // read from one fetch; one that imports itself, along any path, stops
    // there.
    std::optional<bool> add_fetched(net::Url const& url, int depth, std::string_view nonce,
        std::optional<std::string> const& layer = std::nullopt, std::vector<std::string> const& layers_first = {},
        std::vector<std::vector<ComponentValue>> const& scopes = {})
    {
        std::string const key = url.serialize(true);
        if (std::find(importing.begin(), importing.end(), key) != importing.end())
            return std::nullopt;
        if (out.size() >= max_sheets || !fetch)
            return std::nullopt;
        auto asked = fetched_texts.find(key);
        if (asked == fetched_texts.end()) {
            std::optional<FetchedSheet> const fetched = fetch(url, nonce);
            std::optional<std::string> text;
            if (fetched)
                text = fetched->text ? *fetched->text : decode_stylesheet(fetched->bytes, fetched->content_type, page_encoding);
            asked = fetched_texts.emplace(key, std::move(text)).first;
        }
        if (!asked->second)
            return false;
        importing.push_back(key);
        bool const whole = add_text(*asked->second, url, depth, layer, layers_first, scopes);
        importing.pop_back();
        return whole;
    }

    // Whether every sheet the text imports came.
    bool add_text(std::string text, std::optional<net::Url> const& url, int depth,
        std::optional<std::string> const& layer = std::nullopt, std::vector<std::string> const& layers_first = {},
        std::vector<std::vector<ComponentValue>> const& scopes = {})
    {
        bool whole = true;
        if (depth < max_import_depth) {
            // An imported sheet's layers sit inside the importing sheet's.
            auto const within = [&](std::string const& name) { return layer ? *layer + "." + name : name; };
            for (ImportRule const& import : import_rules(text, media)) {
                std::optional<net::Url> const target = net::parse_url(import.url, url ? &*url : nullptr);
                if (!target)
                    continue;
                std::optional<std::string> inner = layer;
                if (import.layer) {
                    // An anonymous layer: a segment no page can write.
                    inner = within(import.layer->empty() ? "\x01" + std::to_string(++anonymous_layers) : *import.layer);
                }
                std::vector<std::string> first = layers_first;
                for (std::string const& name : import.layers_before)
                    first.push_back(within(name));
                std::vector<std::vector<ComponentValue>> inside = scopes;
                if (import.scope)
                    inside.push_back(*import.scope);
                std::optional<bool> const came = add_fetched(*target, depth + 1, {}, inner, first, inside);
                if (came && !*came) {
                    whole = false;
                    // The layer takes its place in the order all the same
                    // (css-cascade-5 §6.4.2): a sheet of nothing, in it.
                    if (inner) {
                        SheetSource empty { std::string(), *target };
                        empty.layer = inner;
                        empty.layers_first = first;
                        empty.owner = owner;
                        out.push_back(std::move(empty));
                    }
                }
            }
        }
        SheetSource source { std::move(text), url };
        source.layer = layer;
        source.layers_first = layers_first;
        source.scopes = scopes;
        source.owner = owner;
        out.push_back(std::move(source));
        return whole;
    }

    // A style element's outcome, by a mark of its text.
    void heard_style(dom::Element const& element, std::string const& text, bool loaded)
    {
        if (links)
            links->push_back(LinkSheetOutcome { &element, "style:" + std::to_string(std::hash<std::string>()(text)), loaded });
    }
};

void walk(dom::Node const& node, net::Url const* base, Collector& collector)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        // An SVG <style> is a stylesheet of the document too (SVG 2 §6.2).
        if (element.is_html("style") || element.is_svg("style") || element.is_html("link"))
            collector.owner = &element;
        if (element.is_html("style") || element.is_svg("style")) {
            // A type other than CSS's leaves the text unprocessed (HTML
            // §4.2.6, SVG 2 §6.2): `text/less`, a template kept in a <style>.
            if (element.find_attribute("type")) {
                std::string const type = lowercased(attribute(element, "type"));
                if (!type.empty() && type != "text/css")
                    return;
            }
            if (!media_query_matches(attribute(element, "media"), collector.media))
                return;
            std::string text;
            for (dom::Node const* child : element.children()) {
                if (child->is_text())
                    text += static_cast<dom::Text const*>(child)->data;
            }
            // A sheet the object model disabled is out; one it changed is
            // what it made (CSSOM §6.1), which no inline policy judges —
            // until the element's own text is rewritten, which replaces it.
            if (std::shared_ptr<dom::ScriptedSheet> const scripted = element.document().scripted_sheet(element)) {
                if (scripted->disabled)
                    return;
                if (scripted->changed && scripted->source == text) {
                    std::string written = scripted->text();
                    bool const loaded = collector.add_text(written, base ? std::optional<net::Url>(*base) : std::nullopt, 0);
                    collector.heard_style(element, text, loaded);
                    return;
                }
            }
            // XHTML pages wrap a sheet in a CDATA section; parsed as HTML,
            // the markers arrive as text, and the opening one would swallow
            // the sheet into a bracket block. An XML parser would drop them.
            std::size_t const start = text.find_first_not_of(" \t\n\r\f");
            if (start != std::string::npos && text.compare(start, 9, "<![CDATA[") == 0) {
                std::size_t const end = text.rfind("]]>");
                if (end != std::string::npos && end >= start + 9)
                    text = text.substr(start + 9, end - (start + 9));
            }
            // The page's policy judges the element's text as written.
            if (collector.check && !collector.check(element, text))
                return;
            bool const loaded = collector.add_text(text, base ? std::optional<net::Url>(*base) : std::nullopt, 0);
            collector.heard_style(element, text, loaded);
            return;
        }
        if (element.is_html("link")) {
            bool is_stylesheet = false;
            bool is_alternate = false;
            for (std::string const& token : tokens_of(attribute(element, "rel"))) {
                is_stylesheet = is_stylesheet || token == "stylesheet";
                is_alternate = is_alternate || token == "alternate";
            }
            if (!is_stylesheet || is_alternate || element.find_attribute("disabled"))
                return;
            std::string const type = lowercased(attribute(element, "type"));
            if (!type.empty() && type != "text/css")
                return;
            if (!media_query_matches(attribute(element, "media"), collector.media))
                return;
            std::string const href = attribute(element, "href");
            if (href.empty())
                return;
            std::shared_ptr<dom::ScriptedSheet> const scripted = element.document().scripted_sheet(element);
            if (scripted && scripted->disabled)
                return;
            if (std::optional<net::Url> const target = net::parse_url(href, base)) {
                if (scripted && scripted->changed) {
                    collector.add_text(scripted->text(), *target, 0);
                    return;
                }
                std::optional<bool> const loaded = collector.add_fetched(*target, 0, attribute(element, "nonce"));
                if (loaded && collector.links)
                    collector.links->push_back(LinkSheetOutcome { &element, target->serialize(true), *loaded });
            }
            return;
        }
    }
    for (dom::Node const* child : node.children())
        walk(*child, base, collector);
}

} // namespace

std::uint64_t sheet_text_mark(std::string_view text)
{
    constexpr std::uint64_t factor = 0x9E3779B97F4A7C15ull;
    std::uint64_t mark = factor ^ text.size();
    std::size_t at = 0;
    for (; at + 8 <= text.size(); at += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, text.data() + at, 8);
        mark = (mark ^ word) * factor;
        mark ^= mark >> 29;
    }
    std::uint64_t last = 0;
    if (at < text.size())
        std::memcpy(&last, text.data() + at, text.size() - at);
    mark = (mark ^ last) * factor;
    return mark ^ (mark >> 32);
}

std::vector<SheetSource> collect_stylesheets(dom::Document const& document, net::Url const* base,
    SheetFetcher const& fetch, MediaContext const& media, InlineSheetCheck const& check, std::vector<LinkSheetOutcome>* links)
{
    std::vector<SheetSource> sheets;
    Collector collector { fetch, sheets, media, check, links, {}, {} };
    collector.page_encoding = document.encoding;
    // `base` is the document's own URL; what it names is resolved against
    // the document base URL, which a base element moves (HTML §2.4.3).
    std::optional<net::Url> const named_against
        = base ? std::optional<net::Url>(html::document_base_url(document, *base)) : std::nullopt;
    // Those the host put on (dom::Document::host_sheets).
    auto const add_host_sheets = [&](bool ahead) {
        for (dom::Document::HostSheet const& sheet : document.host_sheets) {
            if (sheet.ahead != ahead)
                continue;
            std::size_t const from = sheets.size();
            std::optional<net::Url> const own = sheet.base.empty() ? named_against : net::parse_url(sheet.base);
            collector.add_text(sheet.text, own, 0);
            for (std::size_t i = from; i < sheets.size(); ++i)
                sheets[i].user = sheet.user;
        }
    };
    add_host_sheets(true);
    walk(document, named_against ? &*named_against : nullptr, collector);
    // The document's adopted sheets come after its own (CSSOM §6.1).
    if (std::vector<std::shared_ptr<dom::ScriptedSheet>> const* adopted = document.adopted(document)) {
        for (std::shared_ptr<dom::ScriptedSheet> const& sheet : *adopted) {
            if (!sheet->disabled)
                collector.add_text(sheet->text(), named_against, 0);
        }
    }
    add_host_sheets(false);
    // Then the faces scripts made (CSS Font Loading's FontFaceSet).
    if (!document.script_font_faces.empty())
        collector.add_text(document.script_font_faces, named_against, 0);
    return sheets;
}

std::string scripted_sheets_signature(dom::Document const& document)
{
    std::string signature;
    for (auto const& [owner, sheet] : document.scripted_sheets)
        signature += std::to_string(sheet->version) + (sheet->disabled ? "d," : ",");
    if (std::vector<std::shared_ptr<dom::ScriptedSheet>> const* adopted = document.adopted(document)) {
        signature += "a";
        for (std::shared_ptr<dom::ScriptedSheet> const& sheet : *adopted)
            signature += std::to_string(reinterpret_cast<std::uintptr_t>(sheet.get())) + ":" + std::to_string(sheet->version)
                + (sheet->disabled ? "d," : ",");
    }
    if (document.host_sheets_version > 0)
        signature += "h" + std::to_string(document.host_sheets_version);
    if (document.script_font_faces_version > 0)
        signature += "f" + std::to_string(document.script_font_faces_version);
    return signature;
}

std::string decode_stylesheet(std::vector<std::uint8_t> const& bytes, std::string_view content_type, std::string_view page_encoding)
{
    std::string_view view(reinterpret_cast<char const*>(bytes.data()), bytes.size());
    std::optional<html::Encoding> encoding;
    if (view.starts_with("\xEF\xBB\xBF")) {
        encoding = html::Encoding::Utf8;
        view.remove_prefix(3);
    } else if (view.starts_with("\xFE\xFF")) {
        encoding = html::Encoding::Utf16Be;
        view.remove_prefix(2);
    } else if (view.starts_with("\xFF\xFE")) {
        encoding = html::Encoding::Utf16Le;
        view.remove_prefix(2);
    }
    if (!encoding) {
        if (std::string const label = charset_parameter(content_type); !label.empty())
            encoding = text_encoding_from_label(label);
    }
    if (!encoding && view.starts_with("@charset \"")) {
        std::size_t const end = view.find('"', 10);
        if (end != std::string_view::npos && end < 10 + 128 && view.substr(end, 2) == "\";")
            encoding = text_encoding_from_label(view.substr(10, end - 10));
        // (A 16-bit one named in bytes that read as ASCII is UTF-8.)
        if (encoding)
            encoding = html::output_encoding(*encoding);
    }
    if (!encoding)
        encoding = text_encoding_from_label(page_encoding);
    std::u32string decoded = html::decode(view, encoding.value_or(html::Encoding::Utf8));
    if (!decoded.empty() && decoded[0] == 0xFEFF)
        decoded.erase(0, 1);
    return to_utf8(decoded);
}

std::optional<ImportPrelude> parse_import_prelude(std::vector<ComponentValue> const& prelude)
{
    ImportPrelude read;
    std::size_t at = 0;
    auto const skip_space = [&] {
        while (at < prelude.size() && prelude[at].is_token(Token::Type::Whitespace))
            ++at;
    };
    skip_space();
    if (at >= prelude.size())
        return std::nullopt;
    ComponentValue const& first = prelude[at];
    if (first.is_token(Token::Type::String) || first.is_token(Token::Type::Url)) {
        read.url = first.token().value;
    } else if (first.is_function() && lowercased(first.function().name) == "url") {
        bool found = false;
        for (ComponentValue const& inner : first.function().values) {
            if (inner.is_token(Token::Type::String) || inner.is_token(Token::Type::Ident)) {
                read.url = inner.token().value;
                found = true;
                break;
            }
        }
        if (!found)
            return std::nullopt;
    } else {
        return std::nullopt;
    }
    ++at;
    // A layer's name: identifiers joined by dots, nothing between them.
    auto const layer_name = [](std::vector<ComponentValue> const& values) -> std::optional<std::string> {
        std::size_t from = 0;
        std::size_t to = values.size();
        while (from < to && values[from].is_token(Token::Type::Whitespace))
            ++from;
        while (to > from && values[to - 1].is_token(Token::Type::Whitespace))
            --to;
        std::string name;
        bool want_ident = true;
        for (std::size_t i = from; i < to; ++i) {
            if (want_ident && values[i].is_token(Token::Type::Ident)) {
                name += values[i].token().value;
                want_ident = false;
            } else if (!want_ident && values[i].is_token(Token::Type::Delim) && values[i].token().delim == U'.') {
                name += '.';
                want_ident = true;
            } else {
                return std::nullopt;
            }
        }
        if (name.empty() || want_ident)
            return std::nullopt;
        return name;
    };
    skip_space();
    if (at < prelude.size()) {
        ComponentValue const& value = prelude[at];
        if (value.is_token(Token::Type::Ident) && lowercased(value.token().value) == "layer") {
            read.layer = std::string();
            ++at;
        } else if (value.is_function() && lowercased(value.function().name) == "layer") {
            if (std::optional<std::string> name = layer_name(value.function().values)) {
                read.layer = std::move(*name);
                ++at;
            }
        }
    }
    skip_space();
    if (at < prelude.size() && prelude[at].is_function() && lowercased(prelude[at].function().name) == "supports") {
        read.supports = prelude[at].function().values;
        ++at;
    }
    skip_space();
    if (at < prelude.size()) {
        ComponentValue const& value = prelude[at];
        if (value.is_token(Token::Type::Ident) && lowercased(value.token().value) == "scope") {
            read.scope.emplace();
            ++at;
        } else if (value.is_function() && lowercased(value.function().name) == "scope") {
            read.scope = value.function().values;
            ++at;
        }
    }
    skip_space();
    std::size_t end = prelude.size();
    while (end > at && prelude[end - 1].is_token(Token::Type::Whitespace))
        --end;
    read.media.assign(prelude.begin() + static_cast<std::ptrdiff_t>(at), prelude.begin() + static_cast<std::ptrdiff_t>(end));
    return read;
}

bool import_is_supported(ImportPrelude const& prelude)
{
    if (!prelude.supports)
        return true;
    // css-cascade-5 §2.1: a declaration alone, or a condition.
    std::vector<ComponentValue> wrapped;
    SimpleBlock block;
    block.open = Token::Type::OpenParen;
    block.values = *prelude.supports;
    wrapped.emplace_back(ComponentValue { std::move(block) });
    return supports_condition_matches(*prelude.supports) || supports_condition_matches(wrapped);
}

std::vector<ImportRule> import_rules(std::string_view sheet_text, MediaContext const& media)
{
    std::vector<ImportRule> imports;
    std::vector<std::string> layers_before;
    std::shared_ptr<Stylesheet const> const sheet = parse_stylesheet_shared(sheet_text);
    for (Rule const& rule : sheet->rules) {
        if (!rule.is_at_rule())
            break; // imports precede every other rule
        AtRule const& at = rule.at_rule();
        std::string const name = lowercased(at.name);
        if (name == "charset")
            continue;
        if (name == "layer") {
            // `@layer a, b;` ahead of the imports puts those layers first.
            if (at.has_block)
                break;
            std::string current;
            for (ComponentValue const& value : at.prelude) {
                if (value.is_token(Token::Type::Ident))
                    current += value.token().value;
                else if (value.is_token(Token::Type::Delim) && value.token().delim == U'.')
                    current += '.';
                else if (value.is_token(Token::Type::Comma) && !current.empty())
                    layers_before.push_back(std::exchange(current, {}));
            }
            if (!current.empty())
                layers_before.push_back(std::move(current));
            continue;
        }
        if (name != "import")
            break;
        std::optional<ImportPrelude> const read = parse_import_prelude(at.prelude);
        if (!read || !import_is_supported(*read) || !media_prelude_matches(read->media, media))
            continue;
        ImportRule import;
        import.url = read->url;
        import.layer = read->layer;
        import.layers_before = layers_before;
        import.scope = read->scope;
        imports.push_back(std::move(import));
    }
    return imports;
}

std::vector<std::string> import_urls(std::string_view sheet_text, MediaContext const& media)
{
    std::vector<std::string> urls;
    for (ImportRule& import : import_rules(sheet_text, media))
        urls.push_back(std::move(import.url));
    return urls;
}

// --- @font-face ------------------------------------------------------------------

namespace {

constexpr std::size_t max_page_fonts = 32;
constexpr std::size_t max_font_bytes = 16u * 1024u * 1024u;
// Fonts declared and left waiting cost a record each and no fetch: the
// bound on them is only against a sheet written to exhaust memory.
constexpr std::size_t max_declared_fonts = 4096;

// A family name: one string, or a run of identifiers joined by spaces.
std::string family_of(std::vector<ComponentValue> const& values)
{
    std::string family;
    bool after_string = false;
    for (ComponentValue const& value : values) {
        if (value.is_token(Token::Type::Whitespace))
            continue;
        if (value.is_token(Token::Type::String) && family.empty() && !after_string) {
            family = value.token().value;
            after_string = true;
            continue;
        }
        if (value.is_token(Token::Type::Ident) && !after_string) {
            if (!family.empty())
                family += ' ';
            family += value.token().value;
            continue;
        }
        return {};
    }
    return family;
}

// url(...) as a token or as a function around a string; empty otherwise.
std::string url_of(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Url))
        return value.token().value;
    if (value.is_function() && lowercased(value.function().name) == "url") {
        for (ComponentValue const& inner : value.function().values) {
            if (inner.is_token(Token::Type::String))
                return inner.token().value;
        }
    }
    return {};
}

// src: a comma-separated list of url(...) [format(...)] [tech(...)] and
// local(...) entries; an entry that starts with anything else is skipped.
std::vector<FontFaceSource> sources_of(std::vector<ComponentValue> const& values)
{
    std::vector<FontFaceSource> out;
    FontFaceSource current;
    bool started = false;
    auto const flush = [&] {
        if (started && (!current.url.empty() || !current.local.empty()))
            out.push_back(current);
        current = {};
        started = false;
    };
    for (ComponentValue const& value : values) {
        if (value.is_token(Token::Type::Whitespace))
            continue;
        if (value.is_token(Token::Type::Comma)) {
            flush();
            continue;
        }
        if (!started) {
            started = true;
            if (std::string url = url_of(value); !url.empty()) {
                current.url = std::move(url);
            } else if (value.is_function() && lowercased(value.function().name) == "local") {
                current.local = family_of(value.function().values);
            }
            continue;
        }
        if (value.is_function() && lowercased(value.function().name) == "format") {
            for (ComponentValue const& inner : value.function().values) {
                if (inner.is_token(Token::Type::String) || inner.is_token(Token::Type::Ident)) {
                    current.format = lowercased(inner.token().value);
                    break;
                }
            }
        }
        // tech(...) and anything else in the entry: no bearing on the choice.
    }
    flush();
    return out;
}

std::optional<FontFaceRule> font_face_of(AtRule const& at)
{
    FontFaceRule rule;
    for (Rule const& child : at.child_rules) {
        if (!child.is_nested_declarations())
            continue;
        for (Declaration const& declaration : child.nested_declarations().declarations) {
            std::string const name = lowercased(declaration.name);
            if (name == "font-family") {
                rule.family = family_of(declaration.value);
            } else if (name == "src") {
                rule.sources = sources_of(declaration.value);
            } else if (name == "font-weight") {
                // One value or two, a range either way round (css-fonts-4
                // §4.4: a reversed range is the same range).
                std::vector<int> weights;
                for (ComponentValue const& value : declaration.value) {
                    if (value.is_token(Token::Type::Number) && value.token().numeric_value >= 1
                        && value.token().numeric_value <= 1000)
                        weights.push_back(static_cast<int>(value.token().numeric_value));
                    else if (value.is_token(Token::Type::Ident)) {
                        std::string const word = lowercased(value.token().value);
                        if (word == "bold")
                            weights.push_back(700);
                        else if (word == "normal")
                            weights.push_back(400);
                    }
                    if (weights.size() == 2)
                        break;
                }
                if (!weights.empty()) {
                    rule.weight = std::min(weights.front(), weights.back());
                    rule.weight_max = std::max(weights.front(), weights.back());
                }
            } else if (name == "font-stretch") {
                std::vector<int> stretches;
                for (ComponentValue const& value : declaration.value) {
                    if (std::optional<int> const percent = font_stretch_percent_of(value))
                        stretches.push_back(*percent);
                    if (stretches.size() == 2)
                        break;
                }
                if (!stretches.empty()) {
                    rule.stretch = std::min(stretches.front(), stretches.back());
                    rule.stretch_max = std::max(stretches.front(), stretches.back());
                }
            } else if (name == "font-style") {
                for (ComponentValue const& value : declaration.value) {
                    if (value.is_token(Token::Type::Ident)) {
                        std::string const word = lowercased(value.token().value);
                        rule.italic = word == "italic" || word == "oblique";
                        break;
                    }
                }
            } else if (name == "unicode-range") {
                // The parser tokenized the value again with unicode ranges
                // allowed (css-syntax-3 §5.4.9), so the ranges arrive whole.
                for (ComponentValue const& value : declaration.value) {
                    if (value.is_token(Token::Type::UnicodeRange)
                        && value.token().range_start <= value.token().range_end && value.token().range_end <= 0x10FFFF)
                        rule.unicode_ranges.emplace_back(value.token().range_start, value.token().range_end);
                }
            }
        }
    }
    if (rule.family.empty() || rule.sources.empty())
        return std::nullopt;
    return rule;
}

} // namespace

std::optional<int> font_stretch_percent_of(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Percentage)) {
        double const percent = value.token().numeric_value;
        return percent >= 0 ? std::optional<int>(static_cast<int>(std::min(percent, 1000.0))) : std::nullopt;
    }
    if (!value.is_token(Token::Type::Ident))
        return std::nullopt;
    std::string const word = lowercased(value.token().value);
    if (word == "ultra-condensed")
        return 50;
    if (word == "extra-condensed")
        return 62;
    if (word == "condensed")
        return 75;
    if (word == "semi-condensed")
        return 87;
    if (word == "normal")
        return 100;
    if (word == "semi-expanded")
        return 112;
    if (word == "expanded")
        return 125;
    if (word == "extra-expanded")
        return 150;
    if (word == "ultra-expanded")
        return 200;
    return std::nullopt;
}

namespace {

void gather_font_faces(std::vector<Rule> const& rules, MediaContext const& media,
    std::vector<FontFaceRule>& out)
{
    for (Rule const& rule : rules) {
        if (!rule.is_at_rule())
            continue;
        AtRule const& at = rule.at_rule();
        if (!at.has_block)
            continue;
        std::string const name = lowercased(at.name);
        if (name == "font-face") {
            if (std::optional<FontFaceRule> face = font_face_of(at))
                out.push_back(std::move(*face));
        } else if (name == "media" && media_prelude_matches(at.prelude, media)) {
            gather_font_faces(at.child_rules, media, out);
        }
    }
}

// Whether a source is worth fetching: a URL in a format this engine reads
// — TrueType and OpenType, plain or in a WOFF or WOFF2 wrapper — or in no
// stated format and not under an extension of one it does not.
bool readable_source(FontFaceSource const& source)
{
    if (source.url.empty())
        return false;
    if (!source.format.empty()) {
        return source.format == "truetype" || source.format == "opentype" || source.format == "woff"
            || source.format == "woff2";
    }
    std::string path = lowercased(source.url);
    if (std::size_t const cut = path.find_first_of("?#"); cut != std::string::npos)
        path.erase(cut);
    for (std::string_view const extension : { ".eot", ".svg", ".svgz" }) {
        if (path.ends_with(extension))
            return false;
    }
    return true;
}

// The hash of a font's bytes, kept by the URL it was fetched from and its
// size, with a fingerprint of its first and last four kilobytes beside
// it: a page's sheets are collected several times as it loads, and its
// megabytes of fonts are not hashed whole each time. A font that changes
// at its URL with the same size differs in the fingerprint, and is
// hashed again. Behind a lock, as the parsed sheets are.
std::uint64_t page_font_hash(std::string const& key, std::vector<std::uint8_t> const& bytes)
{
    struct Kept {
        std::string key;
        std::size_t size;
        std::uint64_t fingerprint;
        std::uint64_t hash;
    };
    static std::mutex mutex;
    static std::vector<Kept> kept; // the most recently used first
    constexpr std::size_t most = 256;
    constexpr std::size_t edge = 4096;
    std::uint64_t fingerprint = 14695981039346656037ull;
    auto const take = [&fingerprint](std::uint8_t const byte) {
        fingerprint ^= byte;
        fingerprint *= 1099511628211ull;
    };
    for (std::size_t i = 0; i < bytes.size() && i < edge; ++i)
        take(bytes[i]);
    for (std::size_t i = bytes.size() > edge ? bytes.size() - edge : 0; i < bytes.size(); ++i)
        take(bytes[i]);
    {
        std::lock_guard<std::mutex> const lock(mutex);
        for (std::size_t i = 0; i < kept.size(); ++i) {
            if (kept[i].size == bytes.size() && kept[i].fingerprint == fingerprint && kept[i].key == key) {
                std::rotate(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(i),
                    kept.begin() + static_cast<std::ptrdiff_t>(i) + 1);
                return kept.front().hash;
            }
        }
    }
    std::uint64_t const hash = text::font_bytes_hash(bytes);
    std::lock_guard<std::mutex> const lock(mutex);
    kept.insert(kept.begin(), Kept { key, bytes.size(), fingerprint, hash });
    if (kept.size() > most)
        kept.pop_back();
    return hash;
}

} // namespace

std::vector<FontFaceRule> font_face_rules(std::string_view sheet_text, MediaContext const& media)
{
    std::vector<FontFaceRule> out;
    std::shared_ptr<Stylesheet const> const sheet = parse_stylesheet_shared(sheet_text);
    gather_font_faces(sheet->rules, media, out);
    return out;
}

std::vector<text::PageFont> collect_page_fonts(std::vector<SheetSource> const& sheets,
    SheetFetcher const& fetch, MediaContext const& media)
{
    return collect_page_fonts(sheets, fetch, media, nullptr);
}

std::vector<text::PageFont> collect_page_fonts(std::vector<SheetSource> const& sheets, SheetFetcher const& fetch,
    MediaContext const& media, std::shared_ptr<text::PageFontLoader> const& on_demand,
    std::function<bool(std::string const&)> const& asked)
{
    std::vector<text::PageFont> fonts;
    if (!fetch && !on_demand)
        return fonts;
    // By URL, once each: the bytes, none for a source that could not be
    // had, and a source still on its way marked as such.
    struct Source {
        std::optional<std::vector<std::uint8_t>> bytes;
        bool pending = false;
    };
    std::map<std::string, Source> fetched;
    for (SheetSource const& sheet : sheets) {
        for (FontFaceRule const& rule : font_face_rules(sheet.text, media)) {
            if (fonts.size() >= (on_demand ? max_declared_fonts : max_page_fonts))
                return fonts;
            // The sources this engine reads, where they are: the ones a
            // fetch is tried from, in order.
            std::vector<net::Url> urls;
            for (FontFaceSource const& source : rule.sources) {
                if (!readable_source(source))
                    continue;
                if (std::optional<net::Url> url = net::parse_url(source.url, sheet.url ? &*sheet.url : nullptr))
                    urls.push_back(std::move(*url));
            }
            if (urls.empty())
                continue;
            auto const waiting = [&](bool coming) {
                auto wait = std::make_shared<text::PageFontWait>();
                for (net::Url const& url : urls)
                    wait->urls.push_back(url.serialize(true));
                wait->loader = on_demand;
                wait->coming = coming;
                text::PageFont font { rule.family, rule.weight, rule.italic, {}, rule.stretch, rule.unicode_ranges,
                    rule.weight_max, rule.stretch_max, 0, std::move(wait) };
                fonts.push_back(std::move(font));
            };
            if (on_demand && !(asked && asked(urls.front().serialize(true)))) {
                waiting(false);
                continue;
            }
            if (!fetch)
                continue;
            for (net::Url const& url : urls) {
                std::string const key = url.serialize(true);
                auto it = fetched.find(key);
                if (it == fetched.end()) {
                    Source got_source;
                    if (std::optional<FetchedSheet> got = fetch(url, {}); got && got->pending)
                        got_source.pending = true;
                    else if (got && !got->bytes.empty() && got->bytes.size() <= max_font_bytes)
                        got_source.bytes = std::move(got->bytes);
                    it = fetched.emplace(key, std::move(got_source)).first;
                }
                // A source on its way is the rule's first readable one: the
                // rule waits for it rather than take a fallback it would
                // then be seen to swap away from.
                if (it->second.pending) {
                    if (on_demand)
                        waiting(true);
                    break;
                }
                if (!it->second.bytes)
                    continue; // unreachable: the next source may do
                fonts.push_back(text::PageFont { rule.family, rule.weight, rule.italic, *it->second.bytes, rule.stretch,
                    rule.unicode_ranges, rule.weight_max, rule.stretch_max, page_font_hash(key, *it->second.bytes), nullptr });
                break;
            }
        }
    }
    return fonts;
}

std::optional<text::PageFontLoad> loaded_page_font(std::string const& address, std::optional<FetchedSheet> got)
{
    if (!got || got->pending || got->bytes.empty() || got->bytes.size() > max_font_bytes)
        return std::nullopt;
    text::PageFontLoad load;
    load.outcome = text::PageFontLoad::Outcome::Loaded;
    load.bytes = std::move(got->bytes);
    load.bytes_hash = page_font_hash(address, load.bytes);
    return load;
}

FontsOnDemand::FontsOnDemand(SheetFetcher fetch)
    : m_fetch(std::make_shared<SheetFetcher>(std::move(fetch)))
{
    m_loader = std::make_shared<text::PageFontLoader>([fetcher = m_fetch](text::PageFontWait const& wait) {
        text::PageFontLoad load;
        if (!*fetcher)
            return load;
        for (std::string const& address : wait.urls) {
            std::optional<net::Url> const url = net::parse_url(address);
            if (!url)
                continue;
            std::optional<FetchedSheet> got = (*fetcher)(*url, {});
            if (got && got->pending) {
                load.outcome = text::PageFontLoad::Outcome::Coming;
                return load;
            }
            if (std::optional<text::PageFontLoad> loaded = loaded_page_font(address, std::move(got)))
                return std::move(*loaded);
            // Unreachable: the next source may do.
        }
        return load;
    });
}

FontsOnDemand::~FontsOnDemand()
{
    // The fonts outlive this in the page's list and the manager's faces;
    // the fetcher does not, and what still waits now waits for good.
    *m_loader = nullptr;
}

void FontsOnDemand::set_fetcher(SheetFetcher fetch)
{
    *m_fetch = std::move(fetch);
}

std::vector<text::PageFont> FontsOnDemand::collect(std::vector<SheetSource> const& sheets, MediaContext const& media) const
{
    if (!text::page_fonts_on_demand())
        return collect_page_fonts(sheets, *m_fetch, media);
    return collect_page_fonts(sheets, *m_fetch, media, m_loader);
}

// --- Media queries -------------------------------------------------------------

namespace {

// Media Queries 4 evaluate in three values: an unknown feature poisons
// its query rather than passing it.
enum class Truth {
    False,
    True,
    Unknown,
};

Truth truth_of(bool value) { return value ? Truth::True : Truth::False; }

Truth truth_not(Truth value)
{
    if (value == Truth::Unknown)
        return Truth::Unknown;
    return value == Truth::True ? Truth::False : Truth::True;
}

Truth truth_and(Truth a, Truth b)
{
    if (a == Truth::False || b == Truth::False)
        return Truth::False;
    if (a == Truth::Unknown || b == Truth::Unknown)
        return Truth::Unknown;
    return Truth::True;
}

Truth truth_or(Truth a, Truth b)
{
    if (a == Truth::True || b == Truth::True)
        return Truth::True;
    if (a == Truth::Unknown || b == Truth::Unknown)
        return Truth::Unknown;
    return Truth::False;
}

bool opens_group(Token const& token)
{
    return token.is(Token::Type::OpenParen) || token.is(Token::Type::Function);
}

class MediaEvaluator {
public:
    MediaEvaluator(std::vector<Token> const& tokens, MediaContext const& media)
        : m_tokens(tokens)
        , m_media(media)
    {
    }

    // A list is true when any query is; an empty list is true.
    bool query_list()
    {
        skip_whitespace();
        if (at_end())
            return true;
        bool any = false;
        while (true) {
            any = any || query() == Truth::True;
            while (!at_end() && !peek().is(Token::Type::Comma))
                ++m_pos;
            if (at_end())
                break;
            ++m_pos;
        }
        return any;
    }

private:
    bool at_end() const { return m_pos >= m_tokens.size(); }
    Token const& peek() const { return m_tokens[m_pos]; }

    void skip_whitespace()
    {
        while (!at_end() && peek().is(Token::Type::Whitespace))
            ++m_pos;
    }

    bool peek_ident(std::string_view name)
    {
        skip_whitespace();
        return !at_end() && peek().is(Token::Type::Ident) && ascii_ci_equals(peek().value, name);
    }

    bool take_ident(std::string_view name)
    {
        if (!peek_ident(name))
            return false;
        ++m_pos;
        return true;
    }

    bool take(Token::Type type)
    {
        skip_whitespace();
        if (at_end() || !peek().is(type))
            return false;
        ++m_pos;
        return true;
    }

    static bool is_comparison(Token const& token)
    {
        return token.is(Token::Type::Delim)
            && (token.delim == U'<' || token.delim == U'>' || token.delim == U'=');
    }

    // <, <=, >, >=, or =; the two-character forms arrive as two delims.
    std::optional<std::string> take_comparison()
    {
        skip_whitespace();
        if (at_end() || !is_comparison(peek()))
            return std::nullopt;
        char32_t const first = peek().delim;
        ++m_pos;
        std::string op(1, static_cast<char>(first));
        if (first != U'=' && !at_end() && peek().is(Token::Type::Delim) && peek().delim == U'=') {
            ++m_pos;
            op += '=';
        }
        return op;
    }

    // Tokens up to the closing paren of the current group, whitespace dropped.
    std::vector<Token> values_until_close()
    {
        std::vector<Token> values;
        int depth = 0;
        while (!at_end()) {
            Token const& token = peek();
            if (token.is(Token::Type::CloseParen) && depth == 0)
                break;
            if (opens_group(token))
                ++depth;
            else if (token.is(Token::Type::CloseParen))
                --depth;
            if (!token.is(Token::Type::Whitespace))
                values.push_back(token);
            ++m_pos;
        }
        return values;
    }

    void close_group()
    {
        int depth = 1;
        while (!at_end() && depth > 0) {
            if (opens_group(peek()))
                ++depth;
            else if (peek().is(Token::Type::CloseParen))
                --depth;
            ++m_pos;
        }
    }

    Truth query()
    {
        skip_whitespace();
        bool negate = false;
        if (take_ident("not"))
            negate = true;
        else
            take_ident("only");
        skip_whitespace();
        Truth result;
        if (!at_end() && peek().is(Token::Type::Ident) && !ascii_ci_equals(peek().value, "and")
            && !ascii_ci_equals(peek().value, "not")) {
            std::string const type = lowercased(peek().value);
            ++m_pos;
            result = truth_of(type == "all" || type == "screen");
            while (take_ident("and"))
                result = truth_and(result, condition());
        } else {
            result = condition_list();
        }
        if (negate)
            result = truth_not(result);
        skip_whitespace();
        if (!at_end() && !peek().is(Token::Type::Comma))
            return Truth::False; // something this grammar does not know
        return result;
    }

    Truth condition_list()
    {
        Truth result = condition();
        while (true) {
            if (take_ident("and"))
                result = truth_and(result, condition());
            else if (take_ident("or"))
                result = truth_or(result, condition());
            else
                break;
        }
        return result;
    }

    Truth condition()
    {
        if (take_ident("not"))
            return truth_not(condition());
        if (!take(Token::Type::OpenParen))
            return Truth::Unknown;
        return parenthesized();
    }

    // After an opening paren: a nested condition, or one feature.
    Truth parenthesized()
    {
        skip_whitespace();
        if (at_end())
            return Truth::Unknown;
        if (peek().is(Token::Type::OpenParen) || peek_ident("not")) {
            Truth const inner = condition_list();
            close_group();
            return inner;
        }
        Truth result = Truth::Unknown;
        if (peek().is(Token::Type::Ident)) {
            std::string const name = lowercased(peek().value);
            ++m_pos;
            skip_whitespace();
            if (take(Token::Type::CloseParen)) {
                if (name == "prefers-reduced-motion")
                    return truth_of(m_media.preferences.reduced_motion);
                return boolean_feature(name);
            }
            if (take(Token::Type::Colon)) {
                result = feature(name, values_until_close());
            } else if (std::optional<std::string> const op = take_comparison()) {
                result = compare(name, *op, values_until_close());
            }
        } else {
            // value op name [op value]
            std::vector<Token> left;
            while (!at_end() && !peek().is(Token::Type::CloseParen) && !is_comparison(peek())) {
                if (!peek().is(Token::Type::Whitespace))
                    left.push_back(peek());
                ++m_pos;
            }
            std::optional<std::string> const op = take_comparison();
            skip_whitespace();
            if (op && !at_end() && peek().is(Token::Type::Ident)) {
                std::string const name = lowercased(peek().value);
                ++m_pos;
                result = compare(name, flipped(*op), left);
                if (std::optional<std::string> const second = take_comparison())
                    result = truth_and(result, compare(name, *second, values_until_close()));
            }
        }
        close_group();
        return result;
    }

    static std::string flipped(std::string const& op)
    {
        if (op == "<")
            return ">";
        if (op == "<=")
            return ">=";
        if (op == ">")
            return "<";
        if (op == ">=")
            return "<=";
        return op;
    }

    // A single length in CSS px; nullopt for anything else.
    std::optional<double> length_px(std::vector<Token> const& values) const
    {
        if (values.size() != 1)
            return std::nullopt;
        Token const& token = values[0];
        if (token.is(Token::Type::Number))
            return token.numeric_value == 0 ? std::optional<double>(0) : std::nullopt;
        if (!token.is(Token::Type::Dimension))
            return std::nullopt;
        std::string const unit = lowercased(token.unit);
        double const value = token.numeric_value;
        double const scale = static_cast<double>(m_media.device_scale);
        if (unit == "px")
            return value * scale;
        if (unit == "em" || unit == "rem")
            return value * 16 * scale;
        if (unit == "vw")
            return value * static_cast<double>(m_media.width) / 100;
        if (unit == "vh")
            return value * static_cast<double>(m_media.height) / 100;
        return std::nullopt;
    }

    // a/b or a number.
    static std::optional<double> ratio(std::vector<Token> const& values)
    {
        if (values.size() == 1 && values[0].is(Token::Type::Number) && values[0].numeric_value > 0)
            return values[0].numeric_value;
        if (values.size() == 3 && values[0].is(Token::Type::Number) && values[1].is(Token::Type::Delim)
            && values[1].delim == U'/' && values[2].is(Token::Type::Number)
            && values[2].numeric_value > 0)
            return values[0].numeric_value / values[2].numeric_value;
        return std::nullopt;
    }

    // Resolution in dots per CSS px.
    static std::optional<double> resolution(std::vector<Token> const& values)
    {
        if (values.size() != 1)
            return std::nullopt;
        Token const& token = values[0];
        if (token.is(Token::Type::Number))
            return token.numeric_value; // the -webkit- ratios are plain numbers
        if (!token.is(Token::Type::Dimension))
            return std::nullopt;
        std::string const unit = lowercased(token.unit);
        if (unit == "dppx" || unit == "x")
            return token.numeric_value;
        if (unit == "dpi")
            return token.numeric_value / 96;
        if (unit == "dpcm")
            return token.numeric_value / 37.8;
        return std::nullopt;
    }

    // The context's value of a range feature.
    std::optional<double> current(std::string const& name) const
    {
        if (name == "width" || name == "device-width")
            return static_cast<double>(m_media.width);
        if (name == "height" || name == "device-height")
            return static_cast<double>(m_media.height);
        if (name == "aspect-ratio" || name == "device-aspect-ratio")
            return static_cast<double>(m_media.width) / static_cast<double>(m_media.height);
        if (name == "resolution" || name == "-webkit-device-pixel-ratio")
            return static_cast<double>(m_media.device_scale);
        if (name == "color")
            return 8;
        if (name == "monochrome")
            return 0;
        return std::nullopt;
    }

    std::optional<double> parse_for(std::string const& name, std::vector<Token> const& values) const
    {
        if (name == "width" || name == "height" || name == "device-width" || name == "device-height")
            return length_px(values);
        if (name == "aspect-ratio" || name == "device-aspect-ratio")
            return ratio(values);
        if (name == "resolution" || name == "-webkit-device-pixel-ratio")
            return resolution(values);
        if (name == "color" || name == "monochrome") {
            if (values.size() == 1 && values[0].is(Token::Type::Number))
                return values[0].numeric_value;
            return std::nullopt;
        }
        return std::nullopt;
    }

    // name op value, e.g. width >= 600px.
    Truth compare(std::string const& name, std::string const& op, std::vector<Token> const& values) const
    {
        std::optional<double> const have = current(name);
        std::optional<double> const want = parse_for(name, values);
        if (!have || !want)
            return Truth::Unknown;
        constexpr double epsilon = 1e-6;
        if (op == "<")
            return truth_of(*have < *want - epsilon);
        if (op == "<=")
            return truth_of(*have <= *want + epsilon);
        if (op == ">")
            return truth_of(*have > *want + epsilon);
        if (op == ">=")
            return truth_of(*have >= *want - epsilon);
        return truth_of(*have > *want - epsilon && *have < *want + epsilon);
    }

    Truth feature(std::string const& name, std::vector<Token> const& values) const
    {
        if (name.starts_with("min-"))
            return compare(name.substr(4), ">=", values);
        if (name.starts_with("max-"))
            return compare(name.substr(4), "<=", values);
        if (name == "-webkit-min-device-pixel-ratio")
            return compare("resolution", ">=", values);
        if (name == "-webkit-max-device-pixel-ratio")
            return compare("resolution", "<=", values);
        if (current(name))
            return compare(name, "=", values);
        // Discrete features: one keyword.
        if (values.size() != 1 || !values[0].is(Token::Type::Ident))
            return Truth::Unknown;
        std::string const value = lowercased(values[0].value);
        if (name == "orientation")
            return truth_of(value == (m_media.width > m_media.height ? "landscape" : "portrait"));
        if (name == "prefers-color-scheme")
            return truth_of(value == (m_media.preferences.dark ? "dark" : "light"));
        if (name == "prefers-reduced-motion")
            return truth_of(value == (m_media.preferences.reduced_motion ? "reduce" : "no-preference"));
        if (name == "prefers-reduced-transparency" || name == "prefers-contrast" || name == "prefers-reduced-data")
            return truth_of(value == "no-preference");
        if (name == "forced-colors" || name == "inverted-colors")
            return truth_of(value == "none");
        if (name == "hover" || name == "any-hover")
            return truth_of(value == "hover");
        if (name == "pointer" || name == "any-pointer")
            return truth_of(value == "fine");
        if (name == "scripting")
            return truth_of(value == "none");
        if (name == "update")
            return truth_of(value == "fast");
        if (name == "overflow-block" || name == "overflow-inline")
            return truth_of(value == "scroll");
        if (name == "display-mode")
            return truth_of(value == "browser");
        if (name == "color-gamut")
            return truth_of(value == "srgb");
        if (name == "dynamic-range" || name == "video-dynamic-range")
            return truth_of(value == "standard");
        return Truth::Unknown;
    }

    // (name) alone: true when the feature's value is not zero or none.
    static Truth boolean_feature(std::string const& name)
    {
        if (name == "width" || name == "height" || name == "device-width" || name == "device-height"
            || name == "aspect-ratio" || name == "resolution" || name == "color" || name == "hover"
            || name == "any-hover" || name == "pointer" || name == "any-pointer"
            || name == "orientation")
            return Truth::True;
        if (name == "monochrome" || name == "grid" || name == "scripting"
            || name == "prefers-reduced-motion" || name == "prefers-contrast"
            || name == "forced-colors" || name == "inverted-colors")
            return Truth::False;
        return Truth::Unknown;
    }

    std::vector<Token> const& m_tokens;
    MediaContext const& m_media;
    std::size_t m_pos = 0;
};

void flatten(std::vector<ComponentValue> const& values, std::vector<Token>& out)
{
    for (ComponentValue const& value : values) {
        if (value.is_token()) {
            out.push_back(value.token());
            continue;
        }
        if (value.is_function()) {
            Token open;
            open.type = Token::Type::Function;
            open.value = value.function().name;
            out.push_back(open);
            flatten(value.function().values, out);
            Token close;
            close.type = Token::Type::CloseParen;
            out.push_back(close);
            continue;
        }
        SimpleBlock const& block = value.block();
        Token open;
        open.type = block.open;
        out.push_back(open);
        flatten(block.values, out);
        Token close;
        close.type = block.open == Token::Type::OpenParen ? Token::Type::CloseParen
            : block.open == Token::Type::OpenSquare          ? Token::Type::CloseSquare
                                                             : Token::Type::CloseBrace;
        out.push_back(close);
    }
}

} // namespace

bool media_query_matches(std::string_view query_list, MediaContext const& media)
{
    std::vector<Token> const tokens = Tokenizer::tokenize(query_list);
    return MediaEvaluator(tokens, media).query_list();
}

bool media_prelude_matches(std::vector<ComponentValue> const& prelude, MediaContext const& media)
{
    std::vector<Token> tokens;
    flatten(prelude, tokens);
    return MediaEvaluator(tokens, media).query_list();
}

}

