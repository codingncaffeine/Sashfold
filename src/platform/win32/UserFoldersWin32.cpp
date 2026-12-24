// The downloads folder on Windows: the Downloads known folder, wherever the
// user has moved it, else Downloads in the profile folder.
#include "platform/UserFolders.h"

#include <cstdlib>
#include <string>

#include <windows.h>

#include <knownfolders.h>
#include <shlobj.h>

namespace sashfold::platform {

namespace {

std::string narrow(wchar_t const* text)
{
    int const length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
        return {};
    std::string out(static_cast<std::size_t>(length - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), length, nullptr, nullptr);
    return out;
}

}

std::string downloads_folder()
{
    PWSTR known = nullptr;
    std::string folder;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, nullptr, &known)) && known)
        folder = narrow(known);
    CoTaskMemFree(known);
    if (!folder.empty())
        return folder;
    char const* const home = std::getenv("USERPROFILE");
    if (!home || !*home)
        return {};
    return std::string(home) + "\\Downloads";
}

}
