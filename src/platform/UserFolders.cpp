#include "platform/UserFolders.h"

#include <cstddef>

namespace sashfold::platform {

namespace {

bool is_blank(char c) { return c == ' ' || c == '\t'; }

std::string_view without_trailing_slashes(std::string_view path)
{
    while (path.size() > 1 && path.back() == '/')
        path.remove_suffix(1);
    return path;
}

}

std::string xdg_user_folder(std::string_view user_dirs, std::string_view key, std::string_view home)
{
    home = without_trailing_slashes(home);
    std::string found;
    while (!user_dirs.empty()) {
        std::size_t const end = user_dirs.find('\n');
        std::string_view line = user_dirs.substr(0, end);
        user_dirs.remove_prefix(end == std::string_view::npos ? user_dirs.size() : end + 1);
        while (!line.empty() && is_blank(line.front()))
            line.remove_prefix(1);
        if (!line.starts_with(key))
            continue;
        line.remove_prefix(key.size());
        while (!line.empty() && is_blank(line.front()))
            line.remove_prefix(1);
        if (!line.starts_with('='))
            continue;
        line.remove_prefix(1);
        while (!line.empty() && is_blank(line.front()))
            line.remove_prefix(1);
        if (!line.starts_with('"'))
            continue;
        line.remove_prefix(1);
        // Under the home folder, or a whole path: nothing else is a folder.
        std::string path;
        if (line.starts_with("$HOME/")) {
            if (home.empty())
                continue;
            path = std::string(home) + "/";
            line.remove_prefix(6);
        } else if (!line.starts_with('/')) {
            continue;
        }
        // Up to the closing quote; a backslash keeps the character after it.
        bool closed = false;
        while (!line.empty()) {
            char const c = line.front();
            line.remove_prefix(1);
            if (c == '"') {
                closed = true;
                break;
            }
            if (c == '\\' && !line.empty()) {
                path += line.front();
                line.remove_prefix(1);
            } else {
                path += c;
            }
        }
        if (!closed)
            continue;
        found = std::string(without_trailing_slashes(path));
    }
    if (found == home)
        return {};
    return found;
}

}
