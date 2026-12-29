#pragma once

// about:addons: the reader's extensions — each with its version, where it
// came from and whether its package is signed — and what can be done with
// one: turned off and on, or removed. One is added from a file (an .xpi or
// a .crx) or, for a developer, from a folder. Each says whether it works in
// private tabs too, which none does until the reader lets it. The page is laid out as the
// downloads and history pages are, and acts the same way: a link of the
// page names what is asked in the page's own address, the shell does it and
// draws the page again. Pure: the shell hands in the list.

#include "ext/Store.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// What an address of the page asks for, read from its query.
struct AddonsRequest {
    std::optional<std::string> install; // the path of a file or folder to install
    bool choose_file = false; // the system's chooser, for a package
    bool choose_folder = false; // the same, for a developer's folder
    std::optional<std::string> on; // an extension turned on, by its identity
    std::optional<std::string> off;
    std::optional<std::string> private_on; // let into private tabs
    std::optional<std::string> private_off; // kept out of them
    std::optional<std::string> remove;
    bool sure = false; // the removal was confirmed

    bool acts() const { return install || choose_file || choose_folder || on || off || private_on || private_off || remove; }
};

AddonsRequest addons_request_of(std::optional<std::string> const& url_query);
// The address that has the page install what is at `path`.
std::string addons_install_address(std::string_view path);

struct AddonsPageContent {
    std::vector<ext::Installed> extensions; // as the store lists them
    std::string notice; // what was just done, or why it was not
    std::vector<std::string> details; // more lines under the notice
    // An extension whose removal is asked and not yet confirmed: its row
    // asks once more, in place of what can be done with it.
    std::optional<ext::Installed> removing;
    // Whether extensions run in this build yet; while they do not, the page
    // says so above the list.
    bool runs = false;
};

std::string addons_page(AddonsPageContent const& content);

}
