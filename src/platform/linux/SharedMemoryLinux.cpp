#include "platform/SharedMemory.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <limits>

namespace sashfold::platform {

namespace {

// Each block keeps a descriptor for as long as its maker may have to hand it
// over, and a process is given few of them to begin with (1,024 by custom,
// with leave to raise that itself). So the limit is raised, and blocks take
// no more than half of it: the rest is for connections and files.
std::atomic<std::int64_t> descriptors_held { 0 };

std::int64_t most_descriptors()
{
    static std::int64_t const most = [] {
        rlimit limit {};
        if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
            return std::int64_t { 256 };
        rlim_t const wanted = std::min<rlim_t>(limit.rlim_max, 65536);
        if (limit.rlim_cur < wanted) {
            rlimit const raised { wanted, limit.rlim_max };
            if (setrlimit(RLIMIT_NOFILE, &raised) == 0)
                limit.rlim_cur = wanted;
        }
        return static_cast<std::int64_t>(std::min<rlim_t>(limit.rlim_cur, 65536) / 2);
    }();
    return most;
}

std::uint8_t* mapped(int descriptor, std::size_t size, int protection)
{
    void* const at = mmap(nullptr, size, protection, MAP_SHARED, descriptor, 0);
    return at == reinterpret_cast<void*>(static_cast<std::intptr_t>(-1)) ? nullptr : static_cast<std::uint8_t*>(at);
}

}

std::shared_ptr<SharedBlock> SharedBlock::make(std::size_t bytes)
{
    std::size_t const page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    if (bytes == 0 || bytes > static_cast<std::size_t>(std::numeric_limits<off_t>::max()) - page)
        return nullptr;
    if (descriptors_held.load() >= most_descriptors())
        return nullptr;
    int const descriptor = memfd_create("sashfold-picture", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (descriptor < 0)
        return nullptr;
    ++descriptors_held;
    std::shared_ptr<SharedBlock> const block(new SharedBlock);
    block->m_descriptor = descriptor;
    std::size_t const size = (bytes + page - 1) / page * page;
    if (ftruncate(block->m_descriptor, static_cast<off_t>(size)) != 0
        || fcntl(block->m_descriptor, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0)
        return nullptr;
    block->m_at = mapped(block->m_descriptor, size, PROT_READ | PROT_WRITE);
    if (!block->m_at)
        return nullptr;
    block->m_size = size;
    return block;
}

std::shared_ptr<SharedBlock> SharedBlock::take(int descriptor, std::size_t bytes)
{
    if (descriptor < 0)
        return nullptr;
    ++descriptors_held;
    std::shared_ptr<SharedBlock> const block(new SharedBlock);
    block->m_descriptor = descriptor;
    // (What is no memory file has no seals to ask for, and fails here.)
    int const seals = fcntl(descriptor, F_GET_SEALS);
    struct stat about {};
    if (bytes == 0 || seals < 0 || !(seals & F_SEAL_SHRINK) || fstat(descriptor, &about) != 0 || about.st_size <= 0
        || static_cast<std::uint64_t>(about.st_size) < bytes)
        return nullptr;
    block->m_at = mapped(descriptor, bytes, PROT_READ);
    if (!block->m_at)
        return nullptr;
    block->m_size = bytes;
    // The mapping holds the memory: a window with many pages open does not
    // keep a descriptor for each of their pictures.
    ::close(descriptor);
    --descriptors_held;
    block->m_descriptor = -1;
    return block;
}

SharedBlock::~SharedBlock()
{
    if (m_at)
        munmap(m_at, m_size);
    if (m_descriptor >= 0) {
        ::close(m_descriptor);
        --descriptors_held;
    }
}

}
