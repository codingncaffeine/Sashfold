#include "ui/BrowserImpl.h"

#include "ext/Omnibox.h"

// The address bar while it is an extension's: its keyword and a space have
// been typed, what follows is told to it, and it answers with rows of its
// own (the omnibox API). It ends with a row taken, or with the reader
// leaving the bar or the keyword.

namespace sashfold::ui {

void Browser::Impl::tell_keyword(std::string const& extension, std::string_view event, std::string const& args_json)
{
    extensions->bus().post_all(extension, "{\"type\":\"event\",\"name\":\"omnibox." + std::string(event) + "\",\"args\":[" + args_json + "]}",
        [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
}

void Browser::Impl::leave_keyword()
{
    if (keyword_use.extension.empty())
        return;
    std::string const extension = std::exchange(keyword_use, {}).extension;
    tell_keyword(extension, "onInputCancelled", {});
}

bool Browser::Impl::suggest_from_extension()
{
    Tab const* const tab = active_tab();
    std::optional<std::string> typed;
    ext::Installed owner;
    std::shared_ptr<ext::Loaded const> loaded;
    // (A keyword two extensions ask for is the one's that was added first.)
    if (address.find(' ') != std::string::npos) {
        for (ext::Installed const& installed : extensions->list()) {
            if (!installed.works_in(tab && is_private(tab->container)))
                continue;
            loaded = extensions->open(installed.id);
            if (loaded && (typed = ext::after_keyword(address, loaded->manifest.omnibox_keyword))) {
                owner = installed;
                break;
            }
        }
    }
    if (!typed) {
        leave_keyword();
        return false;
    }
    if (keyword_use.extension != owner.id) {
        leave_keyword();
        keyword_use.extension = owner.id;
        keyword_use.keyword = address.substr(0, loaded->manifest.omnibox_keyword.size());
        tell_keyword(owner.id, "onInputStarted", {});
    }
    // (The rows it sent for what stood there before stay until it answers.)
    if (*typed != keyword_use.typed) {
        keyword_use.typed = *typed;
        keyword_use.asked = ++keyword_questions;
        tell_keyword(owner.id, "onInputChanged", ext::json_quoted(*typed) + "," + std::to_string(keyword_use.asked));
    }
    auto const own = keyword_defaults.find(owner.id);
    Suggestion first;
    first.kind = Suggestion::Kind::Extension;
    first.url = *typed;
    first.title = own == keyword_defaults.end() ? owner.name : ext::default_description(own->second, *typed);
    first.detail = address;
    suggestions.push_back(std::move(first));
    for (KeywordRow const& offered : keyword_use.rows) {
        Suggestion row;
        row.kind = Suggestion::Kind::Extension;
        row.url = offered.content;
        row.title = offered.description;
        row.detail = keyword_use.keyword + " " + offered.content;
        row.deletable = offered.deletable;
        suggestions.push_back(std::move(row));
        if (suggestions.size() >= 8)
            break;
    }
    suggesting = true;
    dirty.mark();
    return true;
}

void Browser::Impl::enter_keyword(Suggestion const& row, std::string_view disposition)
{
    std::string const extension = std::exchange(keyword_use, {}).extension;
    close_suggestions();
    blur_address();
    sync_address();
    if (extension.empty())
        return;
    // As a press of its button does, this lets it onto the page shown.
    if (Tab const* const tab = active_tab(); tab && tab->current())
        button_presses[{ extension, tab->id }] = page_identity(tab->current()->url);
    tell_keyword(extension, "onInputEntered", ext::json_quoted(row.url) + "," + ext::json_quoted(disposition));
}

void Browser::Impl::delete_keyword_row(std::size_t index)
{
    if (index == 0 || index > keyword_use.rows.size())
        return;
    std::string const said = keyword_use.rows[index - 1].description;
    keyword_use.rows.erase(keyword_use.rows.begin() + static_cast<std::ptrdiff_t>(index - 1));
    address = address_typed;
    caret = address.size();
    address_anchor = caret;
    suggest(false);
    tell_keyword(keyword_use.extension, "onDeleteSuggestion", ext::json_quoted(said));
}

ext::ApiAnswer Browser::Impl::keyword_call(ext::Installed const& installed, ext::Loaded const& loaded, std::string_view method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    if (loaded.manifest.omnibox_keyword.empty()) {
        answer.error = "The extension's manifest names no keyword for the address bar.";
        return answer;
    }
    auto const words = [](JsonValue const& in, std::string_view key) {
        JsonValue const* const value = in.get(key);
        return value && value->is_string() ? value->as_string() : std::string();
    };
    // Only Chrome's descriptions are written with marks.
    bool const chrome = installed.scheme() == "chrome-extension";
    auto const described = [&](JsonValue const& in) { return chrome ? ext::plain_description(words(in, "description")) : words(in, "description"); };
    bool const in_use = address_focus && keyword_use.extension == installed.id;
    if (method == "omnibox.setDefaultSuggestion") {
        std::optional<std::string> const text = described(args);
        if (!text) {
            answer.error = "Invalid XML";
            return answer;
        }
        if (text->empty())
            keyword_defaults.erase(installed.id);
        else
            keyword_defaults[installed.id] = *text;
    } else if (method == "omnibox.sendSuggestions") {
        std::vector<KeywordRow> rows;
        if (JsonValue const* const list = args.get("rows"); list && list->is_array()) {
            for (JsonValue const& one : list->as_array()) {
                std::optional<std::string> const text = described(one);
                if (!text) {
                    answer.error = "Invalid XML";
                    return answer;
                }
                JsonValue const* const deletable = one.get("deletable");
                rows.push_back({ words(one, "content"), *text, deletable && deletable->is_bool() && deletable->as_bool() });
            }
        }
        // An answer to what stood there earlier comes too late.
        JsonValue const* const asked = args.get("id");
        if (!in_use || !asked || !asked->is_number() || asked->as_number() != static_cast<double>(keyword_use.asked))
            return answer;
        keyword_use.rows = std::move(rows);
    } else {
        answer.error = std::string(method) + " is not supported yet.";
        return answer;
    }
    // The list made again: from the first row, with what the reader wrote.
    if (in_use && suggesting) {
        if (suggestion_chosen != 0) {
            address = address_typed;
            caret = address.size();
            address_anchor = caret;
        }
        suggest(false);
    }
    return answer;
}

}
