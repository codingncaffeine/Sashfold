// libFuzzer harness for WebAssembly modules: the binary format decoded, the
// module validated and every body compiled to the machine's own code form.

#include "wasm/Module.h"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    sashfold::wasm::CompileError error;
    (void)sashfold::wasm::compile({ data, size }, {}, &error);
    return 0;
}
