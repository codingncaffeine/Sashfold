// A file opened, or selected in a folder window, by the Windows shell.
#include "platform/OpenFile.h"

#include <string>
#include <thread>

#include <windows.h>

#include <shellapi.h>
#include <shlobj.h>

namespace sashfold::platform {

namespace {

std::wstring wide(std::string const& text)
{
    int const length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(length > 0 ? length : 0), L'\0');
    if (length > 0)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length);
    for (wchar_t& c : out) {
        if (c == L'/')
            c = L'\\';
    }
    return out;
}

bool ask_shell(std::string const& path, OpenAs how)
{
    std::wstring const file = wide(path);
    if (how == OpenAs::File)
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    bool shown = false;
    HRESULT const started = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (PIDLIST_ABSOLUTE const item = ILCreateFromPathW(file.c_str())) {
        shown = SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, nullptr, 0));
        ILFree(item);
    }
    if (SUCCEEDED(started))
        CoUninitialize();
    return shown;
}

}

void open_with_desktop(std::string path, OpenAs how, std::function<void(bool taken)> done)
{
    std::thread([path = std::move(path), how, done = std::move(done)] {
        bool const taken = ask_shell(path, how);
        if (done)
            done(taken);
    }).detach();
}

}
