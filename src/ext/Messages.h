#pragma once

// An extension's words in the reader's language: the `_locales/<locale>/
// messages.json` files of its package, what `i18n.getMessage` answers from
// and what `__MSG_name__` in a manifest or a style sheet stands for.
//
// A message is looked for in the reader's locale ("pt_BR"), then in its
// language alone ("pt"), then in the manifest's default_locale. Names are
// matched without regard to case. In a message `$name$` is a placeholder
// the file defines, `$1` to `$9` what the caller passes, and `$$` a dollar
// sign.

#include "ext/Package.h"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ext {

class Messages {
public:
    Messages() = default;
    // `ui_locale` as the system gives it: "en-US", "en_US" and "en" all do.
    static Messages load(Package const& package, std::string_view default_locale, std::string_view ui_locale,
        std::string_view extension_id, bool firefox = false);

    // The message of that name with its placeholders filled; nullopt when
    // no catalog has it. The names beginning `@@` are the predefined ones
    // (@@extension_id, @@ui_locale, @@bidi_dir and its three siblings).
    std::optional<std::string> get(std::string_view name, std::vector<std::string> const& substitutions = {}) const;
    // The text with every `__MSG_name__` replaced; one that names no message
    // becomes nothing, as in both browsers.
    std::string localize(std::string_view text) const;
    // The reader's locale in the API's spelling: "en-US".
    std::string const& ui_locale() const { return m_ui_locale; }

private:
    struct Message {
        std::string text;
        std::map<std::string, std::string> placeholders; // lowercase name → content
    };
    using Catalog = std::map<std::string, Message>; // lowercase name → message

    static std::optional<Catalog> read_catalog(Package const& package, std::string_view locale);

    std::vector<Catalog> m_catalogs; // the most fitting first
    std::string m_ui_locale = "en-US";
    std::string m_extension_id;
    bool m_firefox = false;
};

}
