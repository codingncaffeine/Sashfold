#include "platform/ReadFile.h"

#if defined(__linux__)
#include "platform/linux/Doorkeeper.h"

#include <cerrno>
#include <unistd.h>
#endif

namespace sashfold::platform {

std::FILE* open_to_read(std::filesystem::path const& path)
{
#if defined(_WIN32)
    return _wfopen(path.c_str(), L"rb");
#else
    std::FILE* file = std::fopen(path.c_str(), "rb");
#if defined(__linux__)
    if (file == nullptr && errno == EACCES && doorkeeper::there()) {
        std::error_code error;
        int const opened = doorkeeper::open_file(std::filesystem::absolute(path, error).string());
        if (opened >= 0 && (file = ::fdopen(opened, "rb")) == nullptr)
            ::close(opened);
    }
#endif
    return file;
#endif
}

std::optional<std::string> read_file(std::filesystem::path const& path, std::uintmax_t most)
{
    std::FILE* const file = open_to_read(path);
    if (file == nullptr)
        return std::nullopt;
    std::string out;
    char some[65536];
    std::size_t got = 0;
    while ((got = std::fread(some, 1, sizeof some, file)) > 0 && out.size() <= most)
        out.append(some, got);
    bool const whole = std::ferror(file) == 0 && out.size() <= most;
    std::fclose(file);
    return whole ? std::optional<std::string>(std::move(out)) : std::nullopt;
}

}
