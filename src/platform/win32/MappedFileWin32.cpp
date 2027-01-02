#include "platform/MappedFile.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace sashfold::platform {

std::shared_ptr<MappedFile const> MappedFile::open(std::filesystem::path const& path, std::uintmax_t most)
{
    HANDLE const file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return nullptr;
    std::shared_ptr<MappedFile> mapped;
    LARGE_INTEGER size {};
    if (::GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 && static_cast<std::uintmax_t>(size.QuadPart) <= most
        && static_cast<std::uintmax_t>(size.QuadPart) <= SIZE_MAX) {
        if (HANDLE const mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            if (void const* const at = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) {
                mapped.reset(new MappedFile);
                mapped->m_data = static_cast<std::uint8_t const*>(at);
                mapped->m_size = static_cast<std::size_t>(size.QuadPart);
                mapped->m_handle = mapping;
            } else {
                ::CloseHandle(mapping);
            }
        }
    }
    ::CloseHandle(file); // (the mapping holds the file)
    return mapped;
}

MappedFile::~MappedFile()
{
    if (m_data != nullptr)
        ::UnmapViewOfFile(m_data);
    if (m_handle != nullptr)
        ::CloseHandle(static_cast<HANDLE>(m_handle));
}

}
