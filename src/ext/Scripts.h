#pragma once
// The scripts an extension registers while it runs, beside the ones its
// manifest names: scripting.registerContentScripts, the userScripts API,
// and Firefox's contentScripts.register. Each is a content script with a
// name the extension gave it (or one made for it), chosen for a document
// by the same rules as the manifest's, and run with them (ui/BrowserExtensions.cpp,
// run_content_scripts). One registered to last is kept in the extension's
// folder in the profile, scripts.json, and is there again in the next
// session; the others end with the session or when the extension is
// turned off.
//
// A user script is one whose source the extension holds as text (a script
// the reader installed in a userscript manager). It runs in a world of its
// own, apart from the extension's content scripts, where it has only the
// messaging the extension turned on for that world.
#include "ext/Manifest.h"

#include <map>
#include <memory>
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

struct RegisteredScript {
    // A file of the package by its path, or source text.
    struct Part {
        bool code = false;
        std::string text;
    };
    std::string id;
    bool user = false; // registered through userScripts
    bool persist = true;
    bool own_world = false; // a user script outside the page's own world
    // A user script of Firefox's second manifest version: it has a world to
    // itself, which the extension's `user_scripts.api_script` prepares with
    // this value (as JSON) before the script runs.
    bool prepared = false;
    std::string metadata = "null";
    std::string world_id; // which of the extension's user script worlds; empty: the default one
    // Which documents it is for, when it runs and where. (Its `js` and
    // `css` are not used: the parts below are, in their order.)
    ContentScript script;
    std::vector<Part> js;
    std::vector<Part> css;

    bool applies_to(net::Url const& url, bool top_frame) const;
};

// What is wrong with the name of a user script world; nothing for one that
// may be used. `named` is null where a call gave none.
std::optional<std::string> world_id_refused(bool main_world, std::string const* named);

class Scripts {
public:
    explicit Scripts(Store& store);
    ~Scripts();

    // What the extension has registered now, in the order it was.
    std::vector<RegisteredScript> of(std::string_view extension);
    // Whether the extension let that user script world send it messages.
    bool user_messaging(std::string_view extension, std::string_view world_id);
    // The policy it gave that world, over the strings its scripts compile;
    // nothing for one that has the extension's own.
    std::optional<std::string> user_policy(std::string_view extension, std::string_view world_id);

    struct World {
        bool messaging = false;
        std::optional<std::string> csp;
    };
    // All of it, for a store elsewhere that is to answer the same (ext/Mirror.h),
    // and as that store is told it.
    struct Registered {
        std::vector<RegisteredScript> scripts;
        std::map<std::string, World, std::less<>> worlds;
    };
    Registered registered(std::string_view extension);
    void hear(std::map<std::string, Registered, std::less<>> all);

    // "scripting.registerContentScripts" and its three companions,
    // "userScripts.*" and "contentScripts.*".
    ApiAnswer call(Context const& caller, Loaded const& loaded, std::string_view method, JsonValue const& args);
    // Whether a method's name is one `call` answers.
    static bool answers(std::string_view method);

    // The extension was turned off or read anew: what it registered for
    // the session is over. Removed: all of it is.
    void end_session(std::string_view extension);
    void forget(std::string_view extension);

private:
    struct Extension {
        bool read = false;
        std::string file;
        std::vector<RegisteredScript> scripts;
        std::map<std::string, World, std::less<>> worlds;
        std::uint64_t made = 0;
    };
    Extension& entry(std::string_view extension);
    void save(Extension const& extension) const;

    Store& m_store;
    std::mutex m_mutex;
    std::map<std::string, Extension, std::less<>> m_extensions;
};

}
