#include "platform/Process.h"

// No process of its own starts the programs here: this one does.

namespace sashfold::platform {

bool split_off_program_starter(ProgramResolver) { return false; }

std::unique_ptr<ChildProcess> ChildProcess::start_named(std::string const& asked, ProgramResolver resolve)
{
    std::optional<ProgramToStart> const wanted = resolve(asked);
    return wanted ? start(wanted->program, wanted->arguments) : nullptr;
}

}
