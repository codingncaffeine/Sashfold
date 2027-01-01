#pragma once

// What one extension keeps through the `storage` API: three areas of named
// values — `local`, `sync` and `session`. A value is whatever JSON the
// extension stored, kept as the text it arrived as and handed back as it
// was. `local` and `sync` are written to a file in the profile and outlast
// the browser; `session` lives until it closes. `sync` is kept on this
// machine like `local`, within the limits the stores give it: there is no
// account for it to follow.
//
// Every member may be called from any thread: an extension's pages run on
// threads of their own and share one of these.

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::ext {

class Storage {
public:
    // Kept in `file` (empty: nowhere, as in a private window), which is
    // read now if it is there.
    explicit Storage(std::string file = {});

    static bool known_area(std::string_view area);

    // The values of those keys that are there; every value for no keys.
    std::map<std::string, std::string> get(std::string_view area, std::vector<std::string> const* keys) const;
    // What a change replaced: each key with the value it had, or nothing.
    using Replaced = std::vector<std::pair<std::string, std::optional<std::string>>>;
    // Stores the values. False with the reason in `error`, and nothing
    // stored, when the area's limits would be passed.
    bool set(std::string_view area, std::vector<std::pair<std::string, std::string>> const& items, Replaced& replaced, std::string& error);
    Replaced remove(std::string_view area, std::vector<std::string> const& keys);
    Replaced clear(std::string_view area);
    // The bytes those keys take (each key's length and its value's), or
    // the whole area's for no keys.
    std::size_t bytes_in_use(std::string_view area, std::vector<std::string> const* keys) const;

    // Whether the extension's scripts in pages of the web may use the area.
    // Until the extension says (storage.<area>.setAccessLevel) they may not use
    // `session`, where what is kept unlocked is kept, and may the others. What
    // it says is written down with the values.
    bool open_to_pages(std::string_view area) const;
    void set_open_to_pages(std::string_view area, bool open);

    // An extension whose manifest asks for "unlimitedStorage" keeps as
    // much in its local area as it likes, as both stores have it. Whether
    // that has been said yet, and the saying.
    bool unlimited_known() const;
    void set_unlimited(bool unlimited);

    // The limits, as the stores give them.
    static constexpr std::size_t local_bytes = 10u * 1024 * 1024;
    static constexpr std::size_t session_bytes = 10u * 1024 * 1024;
    static constexpr std::size_t sync_bytes = 102400;
    static constexpr std::size_t sync_bytes_per_item = 8192;
    static constexpr std::size_t sync_items = 512;

private:
    using Area = std::map<std::string, std::string>;
    Area* area_of(std::string_view name);
    Area const* area_of(std::string_view name) const;
    void write() const;

    mutable std::mutex m_mutex;
    std::optional<bool> m_unlimited;
    std::string m_file;
    Area m_local;
    Area m_sync;
    Area m_session;
    std::map<std::string, bool, std::less<>> m_open_to_pages; // by area, where it was said
};

}
