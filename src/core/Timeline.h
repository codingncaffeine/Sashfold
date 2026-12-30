#pragma once

// What went on between the reader's extensions, the shell and the pages, in
// one file and in the order it happened: SASHFOLD_EXT_TIMELINE=<file> ("-"
// for the error stream) writes a line for every call of the extension API
// with its answer, every event and message handed to a part of an extension
// and how long it had waited, every port, script and style sheet put into a
// page, part that came or went, navigation, and request an extension
// refused or sent elsewhere.
//
//   [2.417] #12 abcdefgh content tab 3 frame 0 doc 4F2A91C0 | call storage.local.get {…} -> {…}
//
// The clock is every trace's (core/TraceClock.h). What a line is about comes
// first: a part of an extension, by its number on the bus (ext/Bus.h), or a
// tab. Any thread may write one.

#include <string>
#include <string_view>

namespace sashfold {

// Whether anyone reads it. Ask before putting a line together.
bool timeline_on();
void timeline(std::string_view who, std::string_view what);
// A text as a line has room for: its beginning, on one line, and how much
// longer it was.
std::string timeline_text(std::string_view text, std::size_t most = 400);
// For tests: written to this file from now on; to none when it is empty.
void timeline_to(std::string const& path);

}
