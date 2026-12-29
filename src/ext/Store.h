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
#include "ext/Messages.h"
#include "ext/Package.h"
#include "ext/Storage.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ext {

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

    // Whether it has any part in a tab: it is on, and the tab is no private
    // one or the reader let it into those.
    bool works_in(bool private_tab) const { return enabled && (!private_tab || (private_allowed && !private_refused)); }

    bool unpacked() const { return container == Container::Folder; }
    std::string scheme() const { return flavor == Flavor::Firefox ? "moz-extension" : "chrome-extension"; }
    // "chrome-extension://<host>/", the address its paths are read against.
    std::string base_address() const { return scheme() + "://" + host + "/"; }
};

// An installed extension opened for use: its files, what its manifest says
// and its words.
struct Loaded {
    Installed entry;
    Package package;
    Manifest manifest;
    Messages messages;
};

class Store {
public:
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
    bool remove(std::string_view id);
    bool set_enabled(std::string_view id, bool enabled);
    // Lets it into private tabs, or keeps it out. False for one that is not
    // installed, and for letting in one whose manifest refuses them.
    bool set_private_allowed(std::string_view id, bool allowed);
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

    std::string json() const;
    bool restore(std::string_view json);
    std::uint64_t changes() const;

private:
    std::optional<std::string> adopt(Package const& package, std::vector<std::uint8_t> const* archive, std::string const& named,
        std::int64_t now, std::vector<std::string>* problems);

    mutable std::mutex m_mutex;
    std::string m_directory;
    std::string m_locale = "en-US";
    std::vector<Installed> m_list;
    std::uint64_t m_changes = 0;
    std::uint64_t m_revisions = 0;
    mutable std::vector<std::pair<std::string, std::shared_ptr<Loaded const>>> m_open;
    std::vector<std::pair<std::string, std::shared_ptr<Storage>>> m_storages;
    Bus m_bus;
};

}
