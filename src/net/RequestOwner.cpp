#include "net/RequestOwner.h"

#include <utility>

namespace sashfold::net {

namespace {

// (In one file: a thread's variable that has to be made, defined in a header,
// is defined once for each file that reads it by some Windows linkers.)
thread_local RequestOwner t_request_owner;

}

RequestOwner current_request_owner()
{
    return t_request_owner;
}

RequestOwnerScope::RequestOwnerScope(RequestOwner owner)
    : m_previous(std::exchange(t_request_owner, std::move(owner)))
{
}

RequestOwnerScope::~RequestOwnerScope()
{
    t_request_owner = std::move(m_previous);
}

}
