#pragma once

// about:downloads: what the reader has downloaded, the latest first — each
// file with where it came from, how big it is and when it arrived, and what
// can be done with it: open it, show it in its folder, download it again, or
// take it off the list (the file stays). It is laid out as the bookmarks and
// history pages are, and acts the same way: a link of the page names what is
// asked in the page's own address, the shell does it and draws the page
// again. Pure: the shell hands in the list and says which files are still
// there.

#include "ui/DownloadList.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// What an address of the page asks for, read from its query.
struct DownloadsRequest {
    std::string search; // the words downloads are looked for by

    std::optional<std::uint64_t> open; // a file, with the program the desktop has for it
    std::optional<std::uint64_t> show; // in its folder
    std::optional<std::uint64_t> again; // downloaded once more, from where it came
    std::optional<std::uint64_t> remove; // off the list; its file stays
    bool clear = false; // the whole list

    // Whether it does anything: such an address is not one to come back
    // to, and the entry keeps the view's.
    bool acts() const { return open || show || again || remove || clear; }
};

DownloadsRequest downloads_request_of(std::optional<std::string> const& url_query);
// The address of the view a request shows, without what it asked to be done.
std::string downloads_view_address(DownloadsRequest const& view);

// A download as the list shows it: with when it arrived, in words, and
// whether its file is still where it was saved.
struct DownloadRow {
    DownloadEntry entry;
    std::string when;
    bool there = true;
};

struct DownloadsPageContent {
    DownloadsRequest view;
    std::vector<DownloadRow> rows; // the latest first
    std::size_t kept = 0; // every download the list holds
    std::string folder; // where downloads are saved; empty when nowhere
    std::string notice; // what was just done, in words; empty for nothing
};

std::string downloads_page(DownloadsPageContent const& content);

}
