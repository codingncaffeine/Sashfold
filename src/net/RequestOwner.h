#pragma once

// Whose request a loader is asked for: the tab whose page asks. Said by
// the shell around its calls into the loader, on the thread that makes
// them, and carried along by a fetch pool onto the thread that does the
// work — so that what judges a request (the reader's extensions) can say
// which tab it was made in, without every call of the loader's naming it.

#include <cstdint>

namespace sashfold::net {

struct RequestOwner {
    std::int64_t tab = -1; // the number extensions know the tab by; -1 for no tab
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
        : m_previous(detail::t_request_owner)
    {
        detail::t_request_owner = owner;
    }
    ~RequestOwnerScope() { detail::t_request_owner = m_previous; }
    RequestOwnerScope(RequestOwnerScope const&) = delete;
    RequestOwnerScope& operator=(RequestOwnerScope const&) = delete;

private:
    RequestOwner m_previous;
};

}
