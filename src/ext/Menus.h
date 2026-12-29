#pragma once
// The entries extensions add to the menu a right-click opens
// (contextMenus, which Firefox also calls menus). An extension makes,
// changes and removes its entries while it runs; each says in which
// contexts it belongs (on a link, a picture, a selection, a field, the
// page itself) and may say for which addresses. Whoever opens the menu asks
// here for the entries that belong, and says which one was chosen.
//
// An extension whose background does not stay running (a service worker,
// an event page) makes its entries once, when it is installed: those are
// kept in its folder in the profile, menus.json, for the next session. One
// whose background page is always there makes them again each time it
// starts, and they end with the session.
#include "ext/MatchPattern.h"
#include "net/Url.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold {
class JsonValue;
}

namespace sashfold::ext {

class Store;
struct ApiAnswer;
struct Context;
struct Loaded;

struct MenuEntry {
    std::string id; // as JSON: a quoted name, or a number
    std::string parent; // the same of the entry it lies under; empty: none
    std::string title;
    std::string type = "normal"; // normal, checkbox, radio, separator
    std::vector<std::string> contexts; // empty: its parent's, or the page for one with no parent
    bool checked = false;
    bool enabled = true;
    bool visible = true;
    std::vector<MatchPattern> document_patterns;
    std::vector<MatchPattern> target_patterns;
    // The target's patterns that are no match patterns: a link's address
    // may be of any scheme ("magnet:*"), and such a pattern is a glob over
    // the whole address.
    std::vector<std::string> target_globs;
};

// Where a menu was opened.
struct MenuPlace {
    net::Url page; // the document under the pointer
    bool frame = false; // which is a frame's
    std::optional<net::Url> link;
    std::optional<net::Url> picture;
    std::optional<net::Url> video;
    std::optional<net::Url> audio;
    std::string selection;
    bool editable = false;
};

// An entry that belongs in a menu, with the ones under it that do.
struct MenuShown {
    MenuEntry entry;
    std::string label; // its title as shown: the selection put in, the marks for a key taken out
    std::vector<MenuShown> children;
};

class Menus {
public:
    explicit Menus(Store& store);
    ~Menus();

    // "create", "update", "remove", "removeAll".
    ApiAnswer call(Context const& caller, Loaded const& loaded, std::string_view verb, JsonValue const& args);

    // The extension's entries for a menu opened there, in the order they
    // were made.
    std::vector<MenuShown> shown(std::string_view extension, MenuPlace const& place);
    // The reader chose the entry: a checkbox turns, a radio entry takes the
    // mark from the others of its run. What it was and what it is, for
    // those two kinds; nothing for an entry that is no longer there.
    struct Chosen {
        MenuEntry entry;
        bool was_checked = false;
    };
    std::optional<Chosen> choose(std::string_view extension, std::string_view id);
    // What a choice tells the extension: the `info` of contextMenus.onClicked.
    static std::string info_json(Chosen const& chosen, MenuPlace const& place, std::uint64_t frame);

    void end_session(std::string_view extension);
    void forget(std::string_view extension);

private:
    struct Extension {
        bool read = false;
        bool lasting = false; // its entries are kept for the next session
        std::string file;
        std::vector<MenuEntry> entries;
    };
    Extension& entries_of(std::string_view extension);
    void save(Extension const& extension) const;

    Store& m_store;
    std::mutex m_mutex;
    std::map<std::string, Extension, std::less<>> m_extensions;
};

}
