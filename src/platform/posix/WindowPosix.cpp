#include "platform/Window.h"

namespace sashfold::platform {

std::unique_ptr<Window> Window::create(std::string const&, WindowPlacement const&, Bitmap const*)
{
    // No window is written for this system. Linux has its Wayland window
    // in platform/linux, macOS its AppKit one in platform/macos.
    return nullptr;
}

}
