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

// One realm's session as the page has it, wherever the window is. Safe from
// any thread.
class Door {
public:
    virtual ~Door() = default;
    virtual std::vector<std::uint8_t> answer(std::vector<std::uint8_t> const& question) = 0;
};
// Begins one; what it is told goes to `tell`, on any thread.
using Opener = std::function<std::unique_ptr<Door>(std::function<void(std::vector<std::uint8_t>)> tell)>;

// The window's side of it.
class Connection final : public Door {
public:
    // `tell` is called on any thread, with the databases locked.
    Connection(idb::Databases& databases, std::function<void(std::vector<std::uint8_t>)> tell);
    std::vector<std::uint8_t> answer(std::vector<std::uint8_t> const& question) override;

private:
    std::unique_ptr<idb::Session> m_session;
};

// The page's side: databases like any others to the scripts.
std::shared_ptr<idb::Databases> asking_databases(std::shared_ptr<idb::Databases> kept);
std::shared_ptr<idb::Databases> asking_databases(Opener open);

}
