#pragma once

// Where programs on a Linux machine keep what would let an intruder be the
// reader somewhere else: keys, saved passwords, tokens, and the profiles of
// other browsers. The browser has no business in them
// (platform/Confine.h's keep_from_reading).

#include <filesystem>
#include <string>
#include <vector>

namespace sashfold::platform {

// Whole paths with every link followed, of files and folders, those that are
// not there included. Of the home the environment names and of the account's.
std::vector<std::string> secret_places();

// Whether a whole path is one of them or under one.
bool is_under(std::string const& path, std::string const& place);

// Whether a file in a secret place is another browser's list of bookmarks,
// which can be brought in from it (ui/BookmarkSources.h).
bool is_bookmarks_of_a_browser(std::filesystem::path const& path);

}
