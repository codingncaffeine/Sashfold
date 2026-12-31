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

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// What an address of the page asks for, read from its query.
struct AddonsRequest {
    std::optional<std::string> install; // the path of a file or folder: looked at, and offered
    std::optional<std::string> from; // an add-on's address at one of the two stores: fetched, and offered
    std::optional<std::uint64_t> offer; // an offer to show again, by its token (a package that was downloaded)
    std::optional<std::uint64_t> accept; // an offer taken up
    std::optional<std::uint64_t> decline;
    bool choose_file = false; // the system's chooser, for a package
    bool choose_folder = false; // the same, for a developer's folder
    std::optional<std::string> on; // an extension turned on, by its identity
    std::optional<std::string> off;
    std::optional<std::string> private_on; // let into private tabs
    std::optional<std::string> private_off; // kept out of them
    std::optional<std::string> take_back; // what the reader granted it since they added it
    std::optional<std::string> remove;
    bool sure = false; // the removal was confirmed; or a path installed without the asking

    bool acts() const
    {
        return install || from || offer || accept || decline || choose_file || choose_folder || on || off || private_on || private_off || take_back || remove;
    }
};

AddonsRequest addons_request_of(std::optional<std::string> const& url_query);
// The address that has the page install what is at `path`.
std::string addons_install_address(std::string_view path);

struct AddonsPageContent {
    std::vector<ext::Installed> extensions; // as the store lists them
    std::string notice; // what was just done, or why it was not
    std::vector<std::string> details; // more lines under the notice
    // An extension looked at and not yet added: the reader is shown what
    // it is and what it asks to be allowed to do, and adds it or does not.
    std::optional<ext::Offer> offer;
    // An extension whose removal is asked and not yet confirmed: its row
    // asks once more, in place of what can be done with it.
    std::optional<ext::Installed> removing;
    // Their pictures, by identity: the data: address of each that has one.
    std::map<std::string, std::string> icons;
};

std::string addons_page(AddonsPageContent const& content);
// The signs of the two lists beside each other, for the page of themes too.
std::string addons_piece_icon();
std::string addons_brush_icon();

}
