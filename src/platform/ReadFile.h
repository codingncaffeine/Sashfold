#pragma once

// Reading a file the reader picked, dropped, typed the address of or keeps
// their settings in. Where the browser has given up opening files it has no
// business with (platform/Confine.h's keep_from_reading), one it may have and
// cannot open itself is opened for it by platform/linux/Doorkeeper.h.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>

namespace sashfold::platform {

// Opened for reading bytes; nullptr when it cannot be. The caller's to close.
std::FILE* open_to_read(std::filesystem::path const& path);

// All of it. Nothing when it cannot be opened or holds more than `most`.
std::optional<std::string> read_file(std::filesystem::path const& path, std::uintmax_t most = UINTMAX_MAX);

}
