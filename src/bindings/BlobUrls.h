// The blob URL store (File API §8): what each blob: URL made by
// URL.createObjectURL names, until it is revoked or the document that made it
// unloads. There is one for the whole process, whichever thread a page runs
// on, so that a URL one page made is read by another it was handed to, by a
// worker, and by the browser itself; each agent holds the ones it made, which
// go with it.
#pragma once

#include "js/Heap.h"
#include "net/Url.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::dom {
class Document;
}

namespace sashfold::bindings {

class BlobUrls {
public:
    // A Blob does not change, so its bytes and type are kept as they were,
    // with the origin of the document that made the URL.
    struct Entry {
        std::vector<std::uint8_t> bytes;
        std::string type;
        net::Url origin;
        std::uint64_t opaque_origin = 0; // which one, when `origin` is opaque
        BlobUrls const* maker = nullptr; // only compared with: it may be gone
        js::HeldOutside held = {}; // its bytes, against the heap of the script that made it
    };

    BlobUrls() = default;
    BlobUrls(BlobUrls const&) = delete;
    BlobUrls& operator=(BlobUrls const&) = delete;
    ~BlobUrls();

    // `document` is only compared with, never followed.
    void add(std::string address, Entry entry, dom::Document const* document);
    // Whoever made it; null when it names nothing. The address has no
    // fragment. (What a document may read is blob_for's to say, in Internal.h.)
    static std::shared_ptr<Entry const> find(std::string const& address);
    // Only for a document of the origin that made it.
    static void revoke(std::string const& address, net::Url const& origin, std::uint64_t opaque_origin);
    void document_gone(dom::Document const* document);
};

}
