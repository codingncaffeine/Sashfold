#pragma once

// What the process gives up for good once it has started, so that a page
// that takes the engine over cannot use it: the first piece of the sandbox
// (the split into processes with rights of their own is the rest).
//
// The browser starts no program itself, so the right to is given up outright.
// (An extension's companion program is started by a process split off before
// this, which is asked by name: platform/Process.h.) With it go
// the calls a browser has no use for and an intruder does: tracing or
// reading another process, mounting, loading kernel code, changing
// namespaces, the kernel's key store. Every thread is covered, those made
// later included, and nothing can give the rights back.
//
// Another gives up speaking to the machine's other programs, but through a
// process that knows what the browser has to say to them.
//
// Another keeps what it writes to its own folders: the profile, the
// downloads folder and whatever a run was told to write on its command
// line. Everything else the user owns — their documents, their shell's
// start-up files, another program's settings — can be read as before and
// no longer changed, made, renamed or removed.
//
// Another gives up reading the places where keys, passwords and other
// browsers' profiles are kept.
//
// What none of them does: the process can still read the user's other files,
// and reach the network. Those need the split into processes.

#include <string>
#include <vector>

namespace sashfold::platform {

// Gives the rights up. False, with the reason in `why_not` when one is
// asked for, where the system has no such filter, the kernel refuses it,
// or the build is one whose own tools need those calls (a sanitizer's leak
// check traces the process as it ends).
bool forbid_new_programs(std::string* why_not = nullptr);

// Gives up, for good and on every thread, opening sockets to anything but the
// network: the service manager, the key agents and whatever else listens on
// this machine are no longer the process's to speak to. What it needs of
// them is asked of platform/linux/Doorkeeper.h. False as above.
bool keep_to_the_network(std::string* why_not = nullptr);

// Gives up, for good and on every thread, reading the files and folders
// named (whole paths, every link in them followed; they need not be there)
// and keeps `kept`, which may be inside one. Names can still be listed. What
// is made later in a folder that leads to a place cannot be read either,
// since the kernel's rules only allow: platform/ReadFile.h has it opened.
// False, with the reason, as below. Linux only.
bool keep_from_reading(std::vector<std::string> const& places, std::vector<std::string> const& kept, std::string* why_not = nullptr);

// Keeps the process's writes, on every thread and for good, to the folders
// named (a file may be named too) and to the few devices a browser writes
// to: the graphics card's, and the one that swallows what it is given.
// Each name must be there already. Writing to a file opened before this is
// not undone, and neither are sockets and pipes: those are not files.
//
// False, with the reason, where the system has no such rule, the kernel is
// too old to have it (Linux before 5.13) or refuses, or a name cannot be
// opened; nothing is given up then. Asking again can only narrow what the
// first asking left.
bool keep_writes_to(std::vector<std::string> const& folders, std::string* why_not = nullptr);

// The same, and with `devices` — nodes the browser opens to speak to, a
// security key's say — kept writable each as one file (written, never made
// or removed). A device that has gone by now is no loss.
bool keep_writes_to(std::vector<std::string> const& folders, std::vector<std::string> const& devices, std::string* why_not = nullptr);

}
