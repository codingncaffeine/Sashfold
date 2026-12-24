#pragma once
// A file handed to the desktop when the reader asks for it: opened with the
// program the reader has for its kind, or shown in the folder it is in.
// Sashfold never starts a program itself. On Linux it asks the desktop
// portal (org.freedesktop.portal.OpenURI: OpenFile and OpenDirectory, the
// file passed as a descriptor), which opens the file, or asks which program
// should; on Windows the shell opens it or selects it in a folder window.
// Asked on a thread of its own, so the window never waits on the desktop.
#include <functional>
#include <string>

namespace sashfold::platform {

enum class OpenAs {
    File, // with the program the desktop has for it
    InFolder, // its folder, with the file marked where the desktop can
};

// `done`, when given, is told on that thread whether the desktop took the
// request: false where there is no desktop to ask, or it refused.
void open_with_desktop(std::string path, OpenAs how, std::function<void(bool taken)> done = {});

}
