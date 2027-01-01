#pragma once

// An origin's databases (storage/IndexedDbSession.h) as a page reaches them:
// every question, every answer and everything a realm is told crosses as
// bytes, so that the page may be in another process than the databases.
//
// Like the files (ui/FilesDoor.h) they are their users', not a tab's: whose
// they are is settled by the window's side when a page is given them, and a
// worker goes on with them after the page that began it.

#include "storage/IndexedDbSession.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace sashfold::ui::databases {

// The window's side of one realm's session. Safe from any thread.
class Connection {
public:
    // `tell` is called on any thread, with the databases locked.
    Connection(idb::Databases& databases, std::function<void(std::vector<std::uint8_t>)> tell);
    std::vector<std::uint8_t> answer(std::vector<std::uint8_t> const& question);

private:
    std::unique_ptr<idb::Session> m_session;
};

// The page's side: databases like any others to the scripts.
std::shared_ptr<idb::Databases> asking_databases(std::shared_ptr<idb::Databases> kept);

}
