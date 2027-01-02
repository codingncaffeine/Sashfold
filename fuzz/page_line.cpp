// libFuzzer harness for what the messages between a page's process and the
// window carry (ui/PageLineWords.h): bytes from a process nobody vouches for.
// The first byte says which message it is taken for. What is read is written
// again, and has to read the same.

#include "a11y/Copy.h"
#include "bindings/Internal.h"
#include "core/Wire.h"
#include "ui/PageLineWords.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

using namespace sashfold::ui;

namespace {

template<typename Message> void there_and_back(std::vector<std::uint8_t> const& bytes)
{
    std::optional<Message> const read = line::read<Message>(bytes);
    if (!read)
        return;
    std::vector<std::uint8_t> const again = line::written(*read);
    std::optional<Message> const twice = line::read<Message>(again);
    if (!twice || line::written(*twice) != again)
        std::abort();
}

}

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (size == 0)
        return 0;
    std::vector<std::uint8_t> const bytes(data + 1, data + size);
    switch (data[0] % 28) {
    case 0: there_and_back<line::Drawn>(bytes); break;
    case 1: there_and_back<line::Dialog>(bytes); break;
    case 2: there_and_back<line::Key>(bytes); break;
    case 3: there_and_back<line::Picture>(bytes); break;
    case 4: there_and_back<line::Sound>(bytes); break;
    case 5: there_and_back<line::SoundFormat>(bytes); break;
    case 6: there_and_back<line::Job>(bytes); break;
    case 7: there_and_back<line::Flag>(bytes); break;
    case 8: there_and_back<line::Turn>(bytes); break;
    case 9: there_and_back<line::Beginning>(bytes); break;
    case 10: there_and_back<line::Looks>(bytes); break;
    case 11: there_and_back<line::WithBlock>(bytes); break;
    case 12: there_and_back<line::Member>(bytes); break;
    case 13: there_and_back<line::Call>(bytes); break;
    case 14: there_and_back<line::Reply>(bytes); break;
    case 15: there_and_back<line::Shows>(bytes); break;
    case 16: there_and_back<line::Navigates>(bytes); break;
    case 17: there_and_back<asks::MenuPlace>(bytes); break;
    case 18: there_and_back<line::File>(bytes); break;
    case 19: there_and_back<line::TreeIs>(bytes); break;
    case 20: there_and_back<line::TreeQuestion>(bytes); break;
    case 21: there_and_back<line::TreeReply>(bytes); break;
    case 24: there_and_back<sashfold::bindings::PortDeed>(bytes); break;
    case 25: there_and_back<sashfold::bindings::WindowDeed>(bytes); break;
    case 26: there_and_back<line::LinkWith>(bytes); break;
    case 27:
        // What one window posts to another in another process.
        static_cast<void>(sashfold::bindings::message_from_wire(bytes));
        break;
    case 22:
        if (std::optional<sashfold::a11y::Change> change = sashfold::a11y::decode_change(bytes)) {
            if (sashfold::a11y::encode(*change) != bytes)
                std::abort();
            sashfold::a11y::Copy copy(1, {});
            copy.take(*change);
            copy.take(std::move(*change)); // (said again, it changes nothing)
        }
        break;
    default: there_and_back<line::Rows>(bytes); break;
    }
    return 0;
}
