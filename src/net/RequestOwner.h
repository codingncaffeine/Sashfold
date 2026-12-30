#pragma once

// Whose request a loader is asked for: the tab whose page asks. Said by
// the shell around its calls into the loader, on the thread that makes
// them, and carried along by a fetch pool onto the thread that does the
// work — so that what judges a request (the reader's extensions) can say
// which tab it was made in, without every call of the loader's naming it.

#include <cstdint>
#include <string>
#include <utility>

namespace sashfold::net {

struct RequestOwner {
    std::int64_t tab = -1; // the number extensions know the tab by; -1 for no tab
    // The frame of the tab's page that asks, or whose document is asked
    // for: 0 for the page's own document. And the frame that one is in: 0
    // for a frame of the page's own document, -1 for the page's document.
    std::int64_t frame = 0;
    std::int64_t parent_frame = -1;
    // The sign-in an extension began in the page that asks (its number,
    // ext/Requests.h); 0 for none. A page shown in no tab has one too.
    std::uint64_t flow = 0;
    // The document that asks and the one its frame is in, by the names
    // extensions know them by; empty for none.
    std::string document = {};
    std::string parent_document = {};
    // Who sent the tab where it is going, for a page's own document: the
    // address of the page whose link, form or script did, or of the
    // extension that did. Empty when it was the reader.
    std::string sent_by = {};
    bool sent_by_opaque = false; // and that page's origin is no one's

    // Whether it says anything at all.
    bool known() const { return tab >= 0 || flow != 0 || !document.empty() || !sent_by.empty(); }
};

namespace detail {
inline thread_local RequestOwner t_request_owner;
}

inline RequestOwner current_request_owner()
{
    return detail::t_request_owner;
}

// The owner of the requests made on this thread until it goes.
class RequestOwnerScope {
public:
    explicit RequestOwnerScope(RequestOwner owner)
        : m_previous(std::exchange(detail::t_request_owner, std::move(owner)))
    {
    }
    ~RequestOwnerScope() { detail::t_request_owner = std::move(m_previous); }
    RequestOwnerScope(RequestOwnerScope const&) = delete;
    RequestOwnerScope& operator=(RequestOwnerScope const&) = delete;

private:
    RequestOwner m_previous;
};

}
