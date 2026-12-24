// The downloads folder where the home folder is $HOME: what the desktop's
// user-dirs.dirs file names, else Downloads in the home folder.
#include "platform/UserFolders.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace sashfold::platform {

std::string downloads_folder()
{
    char const* const home = std::getenv("HOME");
    if (!home || home[0] != '/')
        return {};
    std::filesystem::path config;
    if (char const* const xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] == '/')
        config = xdg;
    else
        config = std::filesystem::path(home) / ".config";
    std::ifstream file(config / "user-dirs.dirs", std::ios::binary);
    if (file) {
        std::string const text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        std::string named = xdg_user_folder(text, "XDG_DOWNLOAD_DIR", home);
        if (!named.empty())
            return named;
    }
    return (std::filesystem::path(home) / "Downloads").string();
}

}
