#pragma once
// A program run beside the browser with its input and its output as pipes:
// what an extension's native messaging host is. No shell is in between;
// the program is named by its path and given its arguments as they are.
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sashfold::platform {

struct ProgramToStart {
    std::string program;
    std::vector<std::string> arguments;
};

// What program a name stands for; nothing when it stands for none.
using ProgramResolver = std::optional<ProgramToStart> (*)(std::string const& asked);

// Splits off, on Linux, the process that starts programs for this one after it
// has given up starting any itself (platform/Confine.h). Called before that,
// and before there is a second thread. It is sent names only, and `resolve`,
// run over there, says what each stands for. False where there is none.
bool split_off_program_starter(ProgramResolver resolve);

class ChildProcess {
public:
    // Null when the program could not be started.
    static std::unique_ptr<ChildProcess> start(std::string const& program, std::vector<std::string> const& arguments);
    // The program a name stands for, started by the process split off for it
    // where there is one, and by this one otherwise.
    static std::unique_ptr<ChildProcess> start_named(std::string const& asked, ProgramResolver resolve);
    // Ends the program if it still runs.
    virtual ~ChildProcess() = default;

    // All of the bytes to its input; false once it no longer takes them.
    virtual bool write(std::span<std::uint8_t const> bytes) = 0;
    // Exactly as many bytes of its output as `into` holds, waited for; false
    // when its output ended first.
    virtual bool read(std::span<std::uint8_t> into) = 0;
    // Its input is closed: a program that reads it sees the end.
    virtual void close_input() = 0;
    // The program is made to end now, from any thread: a read that waits
    // on it returns.
    virtual void end() = 0;
};

}
