#include "platform/HeldFile.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>

namespace sashfold::platform {

namespace {
HANDLE handle_of(std::intptr_t file) { return reinterpret_cast<HANDLE>(file); }
}

std::shared_ptr<HeldFile> HeldFile::open(std::filesystem::path const& path)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return nullptr;
    // (Held open, it may still be written to, renamed and deleted.)
    HANDLE const file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return nullptr;
    std::shared_ptr<HeldFile> held(new HeldFile);
    held->m_file = reinterpret_cast<std::intptr_t>(file);
    LARGE_INTEGER size {};
    if (!GetFileSizeEx(file, &size))
        return nullptr;
    held->m_size = static_cast<std::uint64_t>(size.QuadPart);
    return held;
}

std::shared_ptr<HeldFile> HeldFile::adopt(int) { return nullptr; }

HeldFile::~HeldFile()
{
    if (handle_of(m_file) != INVALID_HANDLE_VALUE)
        CloseHandle(handle_of(m_file));
}

std::size_t HeldFile::read(std::uint64_t offset, std::uint8_t* into, std::size_t count) const
{
    std::size_t got = 0;
    while (got < count) {
        OVERLAPPED at {};
        at.Offset = static_cast<DWORD>(offset + got);
        at.OffsetHigh = static_cast<DWORD>((offset + got) >> 32);
        DWORD some = 0;
        if (!ReadFile(handle_of(m_file), into + got, static_cast<DWORD>(std::min<std::size_t>(count - got, 1u << 30)), &some, &at) || some == 0)
            break;
        got += some;
    }
    return got;
}

int HeldFile::descriptor() const { return -1; }

}
