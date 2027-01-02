#pragma once

// The files the reader has given a page: chosen for one of its file inputs,
// or dropped on it. The window's side keeps where they are, and opens one when
// the page asks for it by its number; the page's side has the number and what
// the site may see of the file — its name, its size, when it last changed —
// and never its path.

#include "core/Wire.h"
#include "dom/Forms.h"
#include "platform/HeldFile.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace sashfold::ui::chosen {

// One file as it is told to the page.
struct File {
    std::uint64_t number = 0;
    std::string name;
    std::uint64_t size = 0;
    double modified = 0;
    std::string type;
    std::string relative;
    template<typename Wire> void fields(Wire& wire) { wire(number, name, size, modified, type, relative); }
    bool operator==(File const&) const = default;
};

// What opens them for the page, wherever the window is. Safe from any thread.
class Opener {
public:
    virtual ~Opener() = default;
    virtual platform::FileAtHand::Opening open(std::uint64_t number, platform::FileAtHand::As as) const = 0;
};

// What one page has been given, on the window's side. Safe from any thread.
class Given final : public Opener {
public:
    enum class By : std::uint8_t { Input, Drop };
    // The same file, as it was at the same moment, keeps its number.
    File give(dom::forms::ChosenFile const& file, By by);
    platform::FileAtHand::Opening open(std::uint64_t number, platform::FileAtHand::As as) const override;
    // Where a file dropped on the page is, for the window to show it in the
    // page's place; empty for any other number.
    std::string dropped(std::uint64_t number) const;

private:
    struct One {
        std::shared_ptr<platform::FileAtHand const> file;
        bool dropped = false;
    };
    mutable std::mutex m_mutex;
    std::vector<One> m_files; // by number, from 1
    std::map<std::tuple<std::string, std::uint64_t, double>, std::uint64_t> m_numbers; // by path, size and time
};

// The page's side: a file as its inputs and its scripts have it.
dom::forms::ChosenFile taken(File told, std::shared_ptr<Opener const> given);
// Its number; 0 for a file that did not come that way.
std::uint64_t number_of(platform::FileAtHand const& file);
// The same file, as it was at the same moment.
bool same(dom::forms::ChosenFile const& a, dom::forms::ChosenFile const& b);

}
