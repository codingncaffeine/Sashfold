#include "platform/Clipboard.h"

#include "platform/macos/Objc.h"

// The system clipboard: AppKit's general pasteboard, read and written by
// the types pages know — text, markup, and a picture as PNG.

#include <cstring>

namespace sashfold::platform {

namespace {

using namespace objc;

id pasteboard()
{
    return Msg<id()>::call(cls("NSPasteboard"), "generalPasteboard");
}

id data_of(std::vector<std::uint8_t> const& bytes)
{
    CFDataRef const made = CFDataCreate(nullptr, bytes.data(), static_cast<CFIndex>(bytes.size()));
    return made ? Msg<id()>::call(as_id(made), "autorelease") : nullptr;
}

}

bool os_write_clipboard(ClipboardContent const& content)
{
    Pool const pool;
    id const board = pasteboard();
    if (!board)
        return false;
    Msg<long()>::call(board, "clearContents");
    bool written = false;
    if (!content.text.empty())
        written = Msg<BOOL(id, id)>::call(board, "setString:forType:", string(content.text), as_id(CFSTR("public.utf8-plain-text"))) || written;
    if (!content.html.empty())
        written = Msg<BOOL(id, id)>::call(board, "setString:forType:", string(content.html), as_id(CFSTR("public.html"))) || written;
    if (!content.png.empty()) {
        if (id const data = data_of(content.png))
            written = Msg<BOOL(id, id)>::call(board, "setData:forType:", data, as_id(CFSTR("public.png"))) || written;
    }
    // Nothing to write is a clipboard emptied, which it now is.
    return written || (content.text.empty() && content.html.empty() && content.png.empty());
}

std::optional<ClipboardContent> os_read_clipboard()
{
    Pool const pool;
    id const board = pasteboard();
    if (!board)
        return std::nullopt;
    ClipboardContent content;
    content.text = utf8(Msg<id(id)>::call(board, "stringForType:", as_id(CFSTR("public.utf8-plain-text"))));
    content.html = utf8(Msg<id(id)>::call(board, "stringForType:", as_id(CFSTR("public.html"))));
    if (id const data = Msg<id(id)>::call(board, "dataForType:", as_id(CFSTR("public.png")))) {
        unsigned long const length = Msg<unsigned long()>::call(data, "length");
        void const* const bytes = Msg<void const*()>::call(data, "bytes");
        if (bytes && length > 0 && length <= largest_clipboard_picture) {
            content.png.resize(length);
            std::memcpy(content.png.data(), bytes, length);
        }
    }
    return content;
}

bool os_start_clipboard_read(std::shared_ptr<ClipboardRead> const& read, std::function<void()> wake)
{
    // The pasteboard answers at once; there is nothing to wait for.
    read->finish(os_read_clipboard());
    if (wake)
        wake();
    return true;
}

std::optional<bool> os_clipboard_offers_content()
{
    Pool const pool;
    id const board = pasteboard();
    if (!board)
        return std::nullopt;
    id const types = Msg<id()>::call(board, "types");
    if (!types)
        return false;
    for (CFStringRef const type : { CFSTR("public.utf8-plain-text"), CFSTR("public.html"), CFSTR("public.png") }) {
        if (Msg<BOOL(id)>::call(types, "containsObject:", as_id(type)))
            return true;
    }
    return false;
}

}
