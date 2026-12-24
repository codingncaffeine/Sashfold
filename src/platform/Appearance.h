#pragma once

// How the desktop is set to look: whether programs are asked to be dark,
// and whether what moves on the screen is to be kept still. Pages are told
// both (the prefers-color-scheme and prefers-reduced-motion media features)
// unless the reader's own settings say otherwise.
//
//   Linux: the desktop portal's org.freedesktop.appearance color-scheme and
//          reduced-motion, and for a desktop whose portal has no word on
//          motion, org.gnome.desktop.interface enable-animations. The
//          portal's SettingChanged signal is listened for, so a desktop
//          turned dark while the browser runs is followed.
//   Windows: the personalization key's AppsUseLightTheme, and
//          SystemParametersInfo's SPI_GETCLIENTAREAANIMATION.
//   Elsewhere: light, with motion.

#include <functional>

namespace sashfold::platform {

struct Appearance {
    bool dark = false;
    bool reduced_motion = false;

    bool operator==(Appearance const&) const = default;
};

// Starts finding the desktop's settings, on a thread of its own where a
// service is asked; until they are known, appearance() answers light, with
// motion. `changed` is called, on that thread, whenever what appearance()
// answers has moved. Only a real window asks: a scripted run is light.
void start_appearance_lookup(std::function<void()> changed);
Appearance appearance();

}
