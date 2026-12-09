#pragma once

// Freeing big structures off the thread that let go of them. A layout lets
// go of the previous one's boxes, a page of its previous box tree: tens of
// thousands of small allocations whose freeing need not hold up the page's
// next frame. What is given here is destroyed later on a thread of its own.
// Only for values whose destructors touch nothing but their own memory and
// reference counts (shared_ptr's are atomic): no locks, no shared caches.

#include <memory>
#include <type_traits>
#include <utility>

namespace sashfold {

void release_later(std::shared_ptr<void const> value);

template <typename T>
void release_later(T&& value)
    requires(!std::is_lvalue_reference_v<T>)
{
    release_later(std::shared_ptr<void const>(std::make_shared<std::decay_t<T>>(std::move(value))));
}

}
