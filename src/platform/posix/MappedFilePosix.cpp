#include "platform/MappedFile.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sashfold::platform {

std::shared_ptr<MappedFile const> MappedFile::open(std::filesystem::path const& path, std::uintmax_t most)
{
    int const descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return nullptr;
    struct stat is {};
    std::shared_ptr<MappedFile> mapped;
    if (::fstat(descriptor, &is) == 0 && S_ISREG(is.st_mode) && is.st_size > 0 && static_cast<std::uintmax_t>(is.st_size) <= most) {
        auto const size = static_cast<std::size_t>(is.st_size);
        void* const at = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, descriptor, 0);
        if (at != MAP_FAILED) {
            mapped.reset(new MappedFile);
            mapped->m_data = static_cast<std::uint8_t const*>(at);
            mapped->m_size = size;
        }
    }
    ::close(descriptor); // (the mapping holds the file)
    return mapped;
}

MappedFile::~MappedFile()
{
    if (m_data != nullptr)
        ::munmap(const_cast<std::uint8_t*>(m_data), m_size);
}

}
