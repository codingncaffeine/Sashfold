// libFuzzer harness for the JavaScript front end: the lexer and the parser
// over the input as a script and as a module. Nothing is run.

#include "js/Heap.h"
#include "js/Parser.h"
#include "js/Strings.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    // Names last as long as the heap that holds them: a new one now and then.
    static std::unique_ptr<js::Heap> heap;
    static int parses = 0;
    if (!heap || ++parses % 2000 == 0)
        heap = std::make_unique<js::Heap>();
    std::u16string const source = js::utf16_from_utf8(std::string_view(reinterpret_cast<char const*>(data), size));
    for (bool const module : { false, true }) {
        js::ParseOptions options;
        options.module = module;
        js::Parser parser(*heap, source, options);
        (void)parser.parse_program("fuzz");
    }
    return 0;
}
