#include "media/Vp9Accelerator.h"

#include "media/Vp9Software.h"

// Where this build has no way to the video hardware yet: Windows (Media
// Foundation) and macOS (VideoToolbox) follow the Linux one. Streams play
// through the processor's decoder.

namespace sashfold::media {

std::unique_ptr<Vp9Accelerator> Vp9Accelerator::open(std::string& error, VideoApi api)
{
    if (api == VideoApi::Any || api == VideoApi::Software)
        return open_software_vp9();
    error = "this build has no way to the machine's video hardware";
    return nullptr;
}

}
