#pragma once

// Whether someone is at the computer: how long it is since anyone used its
// keyboard, mouse or screen, in any program, and whether the screen is
// locked. A password manager locks itself by it (the extensions' idle API).
//
//   Linux: the compositor's ext-idle-notify-v1 tells the window when nobody
//          has used the computer for fifteen seconds and when someone does
//          again; the desktop's screen saver (KDE's, GNOME's) says on the
//          session bus when it locks and unlocks. One without either is
//          always in use, as far as the browser knows.
//   Windows: GetLastInputInfo, and whether the input desktop can be opened,
//          looked at every few seconds while an extension asks.
//   Elsewhere: always in use.

#include <functional>

namespace sashfold::platform {

struct Presence {
    bool locked = false;
    double unused_ms = 0; // since the last use; 0 while in use, or for the first fifteen seconds
};
Presence presence();

// Lets follow_presence() ask the desktop. Only a real window allows it: a
// scripted run hears nothing but what its script says.
void allow_following_presence();
// Starts following, on a thread of its own where there is a service to ask;
// once is enough.
void follow_presence();

// What the system said: nobody has used the computer for `unused_ms`, or,
// with 0, someone just has; the screen is locked, or is not. From any thread.
void set_unused(double unused_ms);
void set_locked(bool locked);
// Called after either has changed, on the thread that said so, until
// another, or nothing, takes its place: none is under way after that.
void set_presence_listener(std::function<void()> changed);

}
