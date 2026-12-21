#pragma once

// The Vulkan loader as each system has it, opened at run time: nothing here
// names it to the linker, so a machine without one runs the program all the
// same.

namespace sashfold::gpu::vulkan {

// The loader, or null where there is none; `loader_name` is what was looked
// for.
void* open_loader();
char const* loader_name();
void* loader_symbol(void* library, char const* name);
void close_loader(void* library);

}
