#include "platform/Memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <psapi.h>

namespace sashfold::platform {

// The working set, through the function kernel32 has carried since
// Windows 7 — looked up by name, so the import table stays as the pledge
// lists it and psapi.dll is never asked for.
std::size_t resident_set_bytes()
{
    using Query = BOOL(WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    static Query const query = [] {
        HMODULE const kernel32 = GetModuleHandleW(L"kernel32.dll");
        return kernel32 ? reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(kernel32, "K32GetProcessMemoryInfo")))
                        : nullptr;
    }();
    if (!query)
        return 0;
    PROCESS_MEMORY_COUNTERS counters {};
    counters.cb = sizeof counters;
    if (!query(GetCurrentProcess(), &counters, sizeof counters))
        return 0;
    return static_cast<std::size_t>(counters.WorkingSetSize);
}

// GlobalMemoryStatusEx is kernel32's own.
std::uint64_t physical_memory_bytes()
{
    MEMORYSTATUSEX status {};
    status.dwLength = sizeof status;
    if (!GlobalMemoryStatusEx(&status))
        return 0;
    return static_cast<std::uint64_t>(status.ullTotalPhys);
}

// The thread's whole reserve: its top is the stack base the thread block
// records, its bottom the base of the reservation a query of any stack
// address returns — the same figures GetCurrentThreadStackLimits gives on
// Windows 8 and later, read from what every Windows has.
std::size_t current_thread_stack_bytes()
{
    NT_TIB const* const tib = reinterpret_cast<NT_TIB const*>(NtCurrentTeb());
    MEMORY_BASIC_INFORMATION info {};
    char here = 0;
    if (!tib || VirtualQuery(&here, &info, sizeof info) == 0)
        return 0;
    auto const top = reinterpret_cast<std::uintptr_t>(tib->StackBase);
    auto const bottom = reinterpret_cast<std::uintptr_t>(info.AllocationBase);
    return top > bottom ? static_cast<std::size_t>(top - bottom) : 0;
}

// The first thread's reserve is the executable's (-Wl,--stack): report it.
std::size_t widen_main_thread_stack(std::size_t)
{
    return current_thread_stack_bytes();
}

// Reserved and committed at once; the system hands a committed page in
// zeroed at its first touch, and not before.
void* reserve_zeroed(std::size_t bytes)
{
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void release_zeroed(void* block, std::size_t)
{
    if (block != nullptr)
        VirtualFree(block, 0, MEM_RELEASE);
}

void* reserve_address_space(std::size_t bytes)
{
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
}

bool commit_pages(void* at, std::size_t bytes)
{
    return bytes == 0 || VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void release_address_space(void* block, std::size_t)
{
    if (block != nullptr)
        VirtualFree(block, 0, MEM_RELEASE);
}

}
