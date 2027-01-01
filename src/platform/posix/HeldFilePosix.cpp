#include "platform/HeldFile.h"

#include "platform/ReadFile.h"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sashfold::platform {

std::shared_ptr<HeldFile> HeldFile::open(std::filesystem::path const& path)
{
    // (Looked at before it is opened: a pipe would be waited for.)
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return nullptr;
    std::FILE* const file = open_to_read(path);
    if (file == nullptr)
        return nullptr;
    int const descriptor = ::fcntl(::fileno(file), F_DUPFD_CLOEXEC, 0);
    std::fclose(file);
    return descriptor < 0 ? nullptr : adopt(descriptor);
}

std::shared_ptr<HeldFile> HeldFile::adopt(int descriptor)
{
    if (descriptor < 0)
        return nullptr;
    std::shared_ptr<HeldFile> held(new HeldFile);
    held->m_file = descriptor;
    struct stat is {};
    if (::fstat(descriptor, &is) != 0 || !S_ISREG(is.st_mode))
        return nullptr;
    held->m_size = static_cast<std::uint64_t>(is.st_size);
    return held;
}

HeldFile::~HeldFile()
{
    if (m_file >= 0)
        ::close(static_cast<int>(m_file));
}

std::size_t HeldFile::read(std::uint64_t offset, std::uint8_t* into, std::size_t count) const
{
    std::size_t got = 0;
    while (got < count) {
        ssize_t const some = ::pread(static_cast<int>(m_file), into + got, count - got, static_cast<off_t>(offset + got));
        if (some < 0 && errno == EINTR)
            continue;
        if (some <= 0)
            break;
        got += static_cast<std::size_t>(some);
    }
    return got;
}

int HeldFile::descriptor() const { return static_cast<int>(m_file); }

}
