#include "ext/Messages.h"

#include <algorithm>

#include "core/Json.h"

namespace sashfold::ext {

namespace {

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Languages written from right to left, by their code.
bool right_to_left(std::string_view locale)
{
    std::string const language = lowered(locale.substr(0, locale.find_first_of("-_")));
    return language == "ar" || language == "he" || language == "fa" || language == "ur" || language == "yi"
        || language == "dv" || language == "ps" || language == "sd" || language == "ug";
}

bool name_character(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '@';
}

// `$1`…`$9` and `$$` in a text, from the caller's substitutions.
// Of several `$` in a row the first is dropped and the rest stay. Firefox
// takes any number of substitutions ("$14"), Chrome nine.
std::string with_substitutions(std::string_view text, std::vector<std::string> const& substitutions, bool many)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '$' || i + 1 >= text.size()) {
            out.push_back(text[i]);
            continue;
        }
        char const next = text[i + 1];
        if (next == '$') {
            while (i + 1 < text.size() && text[i + 1] == '$') {
                out.push_back('$');
                ++i;
            }
        } else if (next >= '1' && next <= '9') {
            std::size_t number = static_cast<std::size_t>(next - '0');
            ++i;
            while (many && i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9') {
                number = std::min<std::size_t>(number * 10 + static_cast<std::size_t>(text[i + 1] - '0'), 1'000'000);
                ++i;
            }
            if (number <= substitutions.size())
                out += substitutions[number - 1];
        } else {
            out.push_back('$');
        }
    }
    return out;
}

}

std::optional<Messages::Catalog> Messages::read_catalog(Package const& package, std::string_view locale)
{
    std::optional<std::string> const text = package.read_text("_locales/" + std::string(locale) + "/messages.json");
    if (!text)
        return std::nullopt;
    std::string_view body = *text;
    if (body.starts_with("\xEF\xBB\xBF"))
        body.remove_prefix(3);
    std::optional<JsonValue> const parsed = JsonValue::parse(body);
    if (!parsed || !parsed->is_object())
        return std::nullopt;
    Catalog catalog;
    for (JsonValue::Member const& member : parsed->as_object()) {
        JsonValue const* const message = member.second.get("message");
        if (!message || !message->is_string())
            continue;
        Message entry;
        entry.text = message->as_string();
        if (JsonValue const* const placeholders = member.second.get("placeholders"); placeholders && placeholders->is_object()) {
            for (JsonValue::Member const& placeholder : placeholders->as_object()) {
                JsonValue const* const content = placeholder.second.get("content");
                if (content && content->is_string())
                    entry.placeholders[lowered(placeholder.first)] = content->as_string();
            }
        }
        catalog[lowered(member.first)] = std::move(entry);
    }
    return catalog;
}

Messages Messages::load(Package const& package, std::string_view default_locale, std::string_view ui_locale,
    std::string_view extension_id, bool firefox)
{
    Messages messages;
    messages.m_firefox = firefox;
    messages.m_extension_id = std::string(extension_id);
    // "en-US" for the API, "en_US" for the folder.
    std::string folder(ui_locale.empty() ? std::string_view("en-US") : ui_locale);
    if (std::size_t const dot = folder.find('.'); dot != std::string::npos)
        folder.erase(dot); // "en_US.UTF-8"
    for (char& c : folder) {
        if (c == '-')
            c = '_';
    }
    messages.m_ui_locale = folder;
    for (char& c : messages.m_ui_locale) {
        if (c == '_')
            c = '-';
    }
    std::vector<std::string> order { folder };
    if (std::size_t const underscore = folder.find('_'); underscore != std::string::npos)
        order.push_back(folder.substr(0, underscore));
    if (!default_locale.empty())
        order.emplace_back(default_locale);
    std::vector<std::string> seen;
    for (std::string const& locale : order) {
        bool repeated = false;
        for (std::string const& earlier : seen)
            repeated = repeated || earlier == locale;
        if (repeated)
            continue;
        seen.push_back(locale);
        if (std::optional<Catalog> catalog = read_catalog(package, locale))
            messages.m_catalogs.push_back(std::move(*catalog));
    }
    return messages;
}

std::optional<std::string> Messages::get(std::string_view name, std::vector<std::string> const& substitutions) const
{
    if (name.starts_with("@@")) {
        bool const rtl = right_to_left(m_ui_locale);
        if (name == "@@extension_id")
            return m_extension_id;
        if (name == "@@ui_locale") {
            std::string locale = m_ui_locale;
            for (char& c : locale) {
                if (c == '-')
                    c = '_';
            }
            return locale;
        }
        if (name == "@@bidi_dir")
            return std::string(rtl ? "rtl" : "ltr");
        if (name == "@@bidi_reversed_dir")
            return std::string(rtl ? "ltr" : "rtl");
        if (name == "@@bidi_start_edge")
            return std::string(rtl ? "right" : "left");
        if (name == "@@bidi_end_edge")
            return std::string(rtl ? "left" : "right");
        return std::nullopt;
    }
    std::string const key = lowered(name);
    for (Catalog const& catalog : m_catalogs) {
        auto const found = catalog.find(key);
        if (found == catalog.end())
            continue;
        Message const& message = found->second;
        // The file's own placeholders first; what they hold may itself be
        // `$1`, which the caller's substitutions then fill.
        std::string filled;
        std::string_view const text = message.text;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '$') {
                while (i < text.size() && text[i] == '$') {
                    filled.push_back('$');
                    ++i;
                }
                --i;
                continue;
            }
            if (text[i] == '$') {
                std::size_t end = i + 1;
                while (end < text.size() && name_character(text[end]))
                    ++end;
                if (end < text.size() && text[end] == '$' && end > i + 1) {
                    auto const placeholder = message.placeholders.find(lowered(text.substr(i + 1, end - i - 1)));
                    if (placeholder != message.placeholders.end()) {
                        filled += placeholder->second;
                        i = end;
                        continue;
                    }
                }
            }
            filled.push_back(text[i]);
        }
        return with_substitutions(filled, substitutions, m_firefox);
    }
    return std::nullopt;
}

std::string Messages::localize(std::string_view text) const
{
    static constexpr std::string_view opener = "__MSG_";
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t const start = text.find(opener, at);
        if (start == std::string_view::npos)
            break;
        std::size_t end = start + opener.size();
        while (end < text.size() && name_character(text[end]) && !text.substr(end).starts_with("__"))
            ++end;
        if (end == start + opener.size() || !text.substr(end).starts_with("__")) {
            out.append(text.substr(at, start + opener.size() - at));
            at = start + opener.size();
            continue;
        }
        out.append(text.substr(at, start - at));
        if (std::optional<std::string> const message = get(text.substr(start + opener.size(), end - start - opener.size())))
            out += *message;
        at = end + 2;
    }
    out.append(text.substr(at));
    return out;
}

}
