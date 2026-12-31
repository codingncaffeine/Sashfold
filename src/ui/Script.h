#pragma once

// --script replay: deterministic event injection into the OS-free
// shell. It is at once the shell-test harness — the same script runs on
// every OS in CI and its chrome screenshots are byte-identical — and the
// proof of the agent-legibility claim: a browser you can drive, and read
// back, from a text file.
//
// One command per line; # starts a comment. Relative paths resolve against
// the script's own directory.
//
//   open <url|path>      navigate (a bare path becomes a file: URL)   tick
//   navigate <typed>     address-bar semantics (https-first for bare hosts)
//   click <x> <y>        left click at window coordinates
//   middle-click <x> <y>
//   click-text <text>    click the center of the first run containing text
//   click-label <label>  click the center of the element with that aria-label
//   assert-switch <on|off> <label>   which way the switch of that label is
//   move <x> <y>         hover
//   wheel <notches>      scroll the content (positive rolls up)
//   wheel-at <x> <y> <notches>   the same, over one window point
//   assert-box-scroll <x> <y> <dx> <dy>   how far the box that scrolls
//                        under that point has moved its content
//   type <text>          type into whatever has focus
//   key <chord>          e.g. Enter, Escape, ctrl+l, alt+left, ctrl+shift+tab
//   back | forward | reload | new-tab [<container>] | close-tab [n] | select-tab <n>
//   begin <url|path>     open without waiting for the load: it is under
//                        way until `settle`, or `stop` lets go of it
//   stop                 the Stop button's doing        settle
//   pass <ms>            the clock moves, no step of loading is taken
//   assert-loading yes|no [<tab>]   whether the tab's page is still coming
//   assert-suggestions <typed> => <url> | <url>   what history would
//                        suggest for what has been typed, best first
//   assert-downloads <names>   the list of downloads, latest first, joined
//                        by " | "; one that failed in (parentheses)
//   press-downloads      a press on the toolbar's downloads button
//   assert-downloads-button none|plain|news   whether the toolbar has the
//                        button, and whether it says a download has arrived
//                        that the reader has not looked at
//   assert-opened open|show <end of path>   what the desktop was last asked
//                        to do with a file (a script's desktop opens nothing)
//   assert-offers <rows>   what the address bar's list shows: each row
//                        "kind: title — detail", the chosen one in
//                        [brackets], joined by " | "; nothing while it is shut
//   assert-address-selected <text>   the selected part of the address bar's text
//   assert-search-engine <name>   the search engine chosen ("" = none)
//   assert-zoom <percent>   the level the page in front is at
//   ctrl-wheel-at <x> <y> <notches>   the wheel with Ctrl held
//   profile-save <name> | profile-restore <name>   one of the profile's
//                        files (zoom.json) held as it stands, and read back
//   profile-load <name> <path>   one of the profile's files read from a
//                        file of the test's
//   assert-profile-file <name> <text>   what the file holds now contains text
//   assert-profile-file-lacks <name> <text>   and does not
//   assert-container <name>   the active tab's container ("" = the default)
//   resize <w> <h>
//   screenshot <path>    write the frame as PNG
//   assert-golden <png>  frame bytes equal the file (--update-goldens blesses)
//   assert-url <url>     assert-address <text>   assert-title <text>
//   assert-address-ends <text>   (a file's address begins with the machine's path)
//   assert-text <text>   assert-no-text <text>   assert-status <text>
//   assert-tabs <n>      assert-scroll <n>       assert-scrolled
//   assert-header-paints <n>   (since `mark`: frames that drew the header alone, a theme's picture having moved)
//   assert-pixel <x> <y> <#rrggbb>
//   assert-focus address|page
//   focus <name>         focus the first form control with that name
//   assert-value <name> <text>   the control's current value
//   assert-focused <name>        the focused control's name ("" = none)
//   drag <x1> <y1> <x2> <y2>     press, move, release the left button
//   select-text <text>   select the first run's occurrence of text
//   assert-selection <text>      the selected text (one line)
//   assert-find <text>   the find bar's count: "3 of 12", "No matches", "" when closed
//   reader               toggle reader mode on the current page
//   assert-hints <n>     the number of keyboard link-hint labels showing
//   inspect-text <text>  devtools: inspect the element of the first run containing text
//   assert-inspected <tag#id.class>   the inspected element
//   advance <ms>         move the pages' clock forward and run the timers due
//   assert-console <text>   the page's console output contains text
//   session-save [<path>]   the tabs, histories and scroll positions as the
//                        shell keeps them between runs, to a file or held
//   session-restore [<path>]   the tabs of that session in place of these
//   palette [<query>]    open the command palette, with the query typed
//   assert-palette <label>   the highlighted command ("" = closed or no match)
//   assert-theme <name>  the theme the chrome is drawn with
//   assert-key-sheet <shows>   a security key sheet over the tab in front
//                        (KeySheet::shows; nothing: none), waited for a
//                        few seconds, as its ceremony runs on threads
//   assert-key-focus <name>    where the sheet's keyboard is
//   click-key-sheet <button>|account <n>   a click on the sheet
//   wait-key-requests <n>      until that many requests have not yet
//                        been told to their pages, then the pages hear
//   assert-tab-key-request <tab> yes|no   the tab has a request
//   accessibility-serve <ms> [<file> [<commands>]]   open the platform's
//                        accessibility bridge (on the bus the environment
//                        names) and run the window's loop for real time, until
//                        the time is up or the file exists: a tool reads the
//                        tree meanwhile, and may append script lines to the
//                        commands file, each run once whole (the count run is
//                        written to <commands>.done)
//   assert-a11y-trees <n>   accessibility trees ever made in this process
//   follow <ms> <commands>   as `wait`, and the lines another program adds to
//                        the commands file meanwhile are run, as above
//   act                  the reader has just acted on the window
//   access-answer allow|deny|ask   what extensions that ask for permissions
//                        are told from here on, at once, acted or not;
//                        `ask`: the question is put to the reader again
//   echo <text>
//   page-script <source>   the rest of the line run as a script in the page

#include "ui/Browser.h"

#include <functional>
#include <iosfwd>
#include <optional>
#include <string>

namespace sashfold::ui {

struct ScriptResult {
    int commands = 0;
    int failures = 0;
    bool ok() const { return failures == 0; }
};

// Commands a test program adds to the language (the security keys a test
// plugs in, say, which the shipped program has no way to make): called with
// a command the runner does not know, it answers nullopt when it does not
// know it either, an empty string when it ran, and otherwise what failed.
// The runner lets the pages settle after each.
using ScriptExtension = std::function<std::optional<std::string>(std::string const& command, std::string const& argument)>;

ScriptResult run_script(Browser& browser, std::string const& path, bool update_goldens,
    std::ostream& out, ScriptExtension extension = {});

}
