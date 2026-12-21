#include "gpu/vulkan/Library.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace sashfold::gpu::vulkan {

#ifdef _WIN32

char const* loader_name() { return "vulkan-1.dll"; }

void* open_loader()
{
    // From the system's own folder and no other: a file of that name beside
    // the program, or in the folder it was started in, is not the driver's.
    return LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

void* loader_symbol(void* library, char const* name)
{
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
}

void close_loader(void* library) { FreeLibrary(static_cast<HMODULE>(library)); }

#else

char const* loader_name() { return "libvulkan.so.1"; }
void* open_loader() { return dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL); }
void* loader_symbol(void* library, char const* name) { return dlsym(library, name); }
void close_loader(void* library) { dlclose(library); }

#endif

}
