#pragma once

// The reader's extensions: what is installed, whether each is on, and the
// packages themselves. An archive that is installed is copied into the
// profile (`<directory>/<id>/<version>.xpi` or `.crx`) and read from there
// from then on; a folder a developer loads is read where it lies, so a
// change to it is there at the next load.
//
// An extension is known by its identity (`id`): a .crx's is the one its
// signature proves, an .xpi's the one its manifest or its signing
// certificate names, a folder's the one its manifest's key gives or, with
// none, one made from its path, as Chrome makes it. Its pages are served
// from an origin of its own: `chrome-extension://<id>/` for a Chrome
// package, and `moz-extension://<a random UUID>/` for a Firefox one, which
// a site cannot guess as it could guess an identity.
//
// The list is one of the profile's files (extensions.json): json() writes
// it, restore() reads it back, and changes() counts what was done to it.
// Every member may be called from any thread.

#include "ext/Bus.h"
#include "ext/Manifest.h"
#include "ext/Menus.h"
#include "ext/Messages.h"
#include "ext/Idle.h"
#include "ext/Names.h"
#include "ext/NativeHosts.h"
#include "ext/Package.h"
#include "ext/Permissions.h"
#include "ext/Requests.h"
#include "ext/Scripts.h"
#include "ext/Storage.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::net {
class CookieJar;
}

namespace sashfold::ext {

struct Mirror;

enum class Flavor : std::uint8_t { Chrome, Firefox };

struct Installed {
    std::string id;
    Flavor flavor = Flavor::Chrome;
    std::string host; // of its origin: the id, or a UUID for a Firefox package
    std::string name; // in the reader's language
    std::string version;
    std::string description;
    std::string path; // the archive in the profile, or the folder it is read from
    std::string options_page; // its page of settings, as a path of its own; empty when it has none
    Container container = Container::Folder;
    Signature signature = Signature::None;
    int manifest_version = 0;
    bool enabled = true;
    // Whether it also works in private tabs. Off until the reader says
    // otherwise, as in both browsers; never on for one whose manifest
    // refuses private windows (`private_refused`).
    bool private_allowed = false;
    bool private_refused = false; // "incognito": "not_allowed"
    // Counts the times its package was installed or read anew in this run:
    // what was started from an earlier one is started again.
    std::uint64_t revision = 0;
    // What happened to it in this run that its background has not been
    // told yet: "install" or "update" (with the version it had), or nothing.
    std::string news;
    std::string previous_version;
    std::int64_t installed_at = 0; // seconds since 1970
    // The proxy settings it made (the proxy API), as the JSON it gave them
    // in; empty for none. They stand in place of the reader's while it is
    // on — of several extensions', the most lately installed one's — and
    // go with it when it is taken away.
    std::string proxy;
    // What the reader has let it have since it was added, of what its
    // manifest says it may ask for (the permissions API).
    Access granted;

    // Whether it has any part in a tab: it is on, and the tab is no private
    // one or the reader let it into those.
    bool works_in(bool private_tab) const { return enabled && (!private_tab || (private_allowed && !private_refused)); }

    bool unpacked() const { return container == Container::Folder; }
    std::string scheme() const { return flavor == Flavor::Firefox ? "moz-extension" : "chrome-extension"; }
    // "chrome-extension://<host>/", the address its paths are read against.
    std::string base_address() const { return scheme() + "://" + host + "/"; }
};

// An extension looked at and not yet installed: what the reader is asked
// about before it is added. `token` names the offer until it is accepted
// or another few have taken its place.
struct Offer {
    std::uint64_t token = 0;
    Installed entry; // as it would be listed
    std::vector<std::string> warnings; // what it asks to be allowed to do (ext/Permissions.h)
    std::string installed_version; // the version it would take the place of; empty for one that is new
};

// An installed extension opened for use: its files, what its manifest says
// and its words.
struct Loaded {
    Installed entry;
    Package package;
    Manifest manifest; // with what the reader has granted since among its permissions
    Access added; // that part of them: granted, and not the manifest's own
    Messages messages;
};

class Store {
public:
    Store();
    ~Store();

    // Where the packages are kept; none can be installed while it is empty.
    void set_directory(std::string directory);
    // The reader's locale ("en-US"), for the names shown and the messages.
    void set_locale(std::string locale);

    std::vector<Installed> list() const;
    std::optional<Installed> find(std::string_view id) const;
    // The extension whose pages live at that host of an extension origin.
    std::optional<Installed> find_host(std::string_view host) const;

    // Installs the folder or archive at `path`, or brings an installed one
    // of the same identity up to it (it stays on or off as it was, at the
    // origin it had). Its identity, or nullopt with the reasons.
    std::optional<std::string> install(std::string const& path, std::int64_t now, std::vector<std::string>* problems = nullptr);
    // The same for an archive that arrived over the network.
    std::optional<std::string> install_archive(std::vector<std::uint8_t> bytes, std::string const& named, std::int64_t now,
        std::vector<std::string>* problems = nullptr);
    // Off the list, and its copy in the profile deleted (a developer's
    // folder is left alone). False for one that is not installed.
    // Looks at the folder or archive without installing it: the offer the
    // reader is shown. Nullopt, with the reasons, for what could not be
    // installed at all.
    std::optional<Offer> offer(std::string const& path, std::vector<std::string>* problems = nullptr);
    std::optional<Offer> offer_archive(std::vector<std::uint8_t> bytes, std::string const& named, std::vector<std::string>* problems = nullptr);
    // An offer that is still there, by its token.
    std::optional<Offer> offered(std::uint64_t token) const;
    // The offer taken up: installed, as install() would. Its identity.
    std::optional<std::string> accept(std::uint64_t token, std::int64_t now, std::vector<std::string>* problems = nullptr);
    void decline(std::uint64_t token);

    // Where the two stores are asked, for a harness to answer in their
    // place: Mozilla's catalog (an address with %s where the add-on's slug
    // goes) and, when not empty, a place Chrome packages are read from by id.
    void set_sources(std::string catalog, std::string chrome_packages);
    std::string catalog() const;
    std::string chrome_packages() const;

    bool remove(std::string_view id);
    bool set_enabled(std::string_view id, bool enabled);
    // Lets it into private tabs, or keeps it out. False for one that is not
    // installed, and for letting in one whose manifest refuses them.
    bool set_private_allowed(std::string_view id, bool allowed);
    // The proxy settings it made, kept (Installed::proxy); empty takes them
    // back. False for one that is not installed.
    bool set_proxy(std::string_view id, std::string value_json);
    // What the reader lets it have, added to what it has; and some of that
    // taken back. Each answers with what changed by it, or nullopt for an
    // extension that is not installed, and tells the extension (onAdded,
    // onRemoved). What the manifest itself asks for
    // is not taken away.
    std::optional<Access> grant(std::string_view id, Access const& access);
    std::optional<Access> revoke(std::string_view id, Access const& access);
    // Whether it may read that site now. Its pages keep asking: what they
    // were opened with may have been added to or taken from since.
    bool may_reach(std::string_view id, net::Url const& url) const;
    // Its news, taken: the next asker finds none.
    std::optional<std::pair<std::string, std::string>> take_news(std::string_view id);

    // The extension opened from where it is kept; null when it is not
    // installed or its package no longer reads. One that is open is shared:
    // the same object until the extension changes.
    std::shared_ptr<Loaded const> open(std::string_view id, std::vector<std::string>* problems = nullptr) const;

    // What the extension keeps through the storage API: one object for all
    // of its pages, in a file beside its package (storage.json) that goes
    // when it is removed. Null for one that is not installed, or with
    // nowhere to keep extensions.
    std::shared_ptr<Storage> storage(std::string_view id);

    // How the extensions' parts reach each other (ext/Bus.h).
    Bus& bus() { return m_bus; }
    Bus const& bus() const { return m_bus; }
    // The extensions' say on the requests pages make (ext/Requests.h).
    Requests& requests() { return *m_requests; }
    // The scripts extensions register while they run (ext/Scripts.h).
    Scripts& scripts() { return *m_scripts; }
    // The entries extensions add to the right-click menu (ext/Menus.h).
    Menus& menus() { return *m_menus; }
    // The addresses of hosts by their names (ext/Names.h).
    Names& names() { return *m_names; }
    // Whether someone is at the computer (ext/Idle.h).
    Idle& idle() { return *m_idle; }
    // The programs on the computer that extensions talk to (ext/NativeHosts.h).
    NativePorts& native_ports() { return *m_native; }
    // The cookie jars the cookies API reads and writes — the reader's own,
    // and the private tabs' — as whoever keeps the jars gives them; null
    // where no one does.
    // A container's jar is asked for by the name its data is filed under
    // (empty: the reader's own).
    void set_cookie_jars(std::function<net::CookieJar*(bool private_tabs, std::string_view container)> jars);
    net::CookieJar* cookie_jar(bool private_tabs, std::string_view container = {}) const;
    // The reader's containers as the window has them now, in its order:
    // each one's number (what Firefox's cookieStoreId names it by) and the
    // name its data is filed under. Told by the shell whenever they change.
    struct ContainerRef {
        std::uint32_t id = 0;
        std::string key;
    };
    void set_containers(std::vector<ContainerRef> containers);
    std::vector<ContainerRef> containers() const;
    // The folder of the profile an extension's own files are kept in (its
    // storage, its rules); empty with nowhere to keep extensions.
    std::string folder_of(std::string_view id) const;

    // --- For pages in a process of their own (ext/Mirror.h) ------------------------
    std::string locale() const;
    // Called after each change that such a page is to know of, before whoever
    // made it goes on: a script that is registered runs in every page that is
    // loaded from then on. From any thread, and maybe for no change at all.
    void set_listener(std::function<void(Store&)> listener);
    // While one of these is there something may change; the listener is called
    // as the outermost of a thread's goes.
    class Telling {
    public:
        explicit Telling(Store& store);
        ~Telling();
        Telling(Telling const&) = delete;
        Telling& operator=(Telling const&) = delete;

    private:
        Store& m_store;
    };
    // This store is another's mirror from here on: it has what that one has,
    // and `file` reads from the packages there.
    using File = std::function<std::optional<std::vector<std::uint8_t>>(Installed const& whose, std::string const& path)>;
    void mirror(Mirror mirror, File file);

    // For a test harness: what extensions say through the test API
    // (browser.test), which their scripts have only while someone listens
    // here. Called on the thread of the script that says it, with the
    // extension's identity and the words as JSON.
    void set_test_listener(std::function<void(std::string const& id, std::string const& json)> listener);
    bool testing() const;
    void test_said(std::string const& id, std::string const& json) const;

    std::string json() const;
    bool restore(std::string_view json);
    std::uint64_t changes() const;

private:
    struct Inspected {
        Installed entry; // without its origin and its place in the profile
        Manifest manifest;
    };
    // What the package is, read and judged; nullopt with the reasons for
    // one that is not to be installed.
    std::optional<Inspected> inspect(Package const& package, std::string const& named, std::vector<std::string>* problems) const;
    std::optional<std::string> adopt(Package const& package, std::vector<std::uint8_t> const* archive, std::string const& named,
        std::int64_t now, std::vector<std::string>* problems);
    std::optional<Offer> make_offer(Package const& package, std::string path, std::vector<std::uint8_t> bytes, std::string const& named,
        std::vector<std::string>* problems);
    struct Pending {
        Offer offer;
        std::string path; // a folder or a file on disk, or
        std::vector<std::uint8_t> bytes; // an archive that arrived
        std::string named;
    };
    std::vector<Pending> m_pending;
    std::uint64_t m_next_token = 1;
    std::string m_catalog = "https://addons.mozilla.org/api/v5/addons/addon/%s/";
    std::string m_chrome_packages;

    mutable std::mutex m_mutex;
    std::string m_directory;
    std::string m_locale = "en-US";
    std::vector<Installed> m_list;
    std::uint64_t m_changes = 0;
    std::uint64_t m_revisions = 0;
    mutable std::vector<std::pair<std::string, std::shared_ptr<Loaded const>>> m_open;
    std::vector<std::pair<std::string, std::shared_ptr<Storage>>> m_storages;
    Bus m_bus;
    std::unique_ptr<Requests> m_requests;
    std::unique_ptr<Scripts> m_scripts;
    std::unique_ptr<Menus> m_menus;
    std::unique_ptr<NativePorts> m_native;
    std::unique_ptr<Names> m_names;
    std::unique_ptr<Idle> m_idle;
    std::function<net::CookieJar*(bool private_tabs, std::string_view container)> m_cookie_jars;
    std::vector<ContainerRef> m_containers;
    std::function<void(std::string const& id, std::string const& json)> m_test_listener;
    std::function<void(Store&)> m_listener;
    File m_file; // set in a mirror
    bool m_mirror_testing = false;
};

}
