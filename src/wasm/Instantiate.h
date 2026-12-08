#pragma once

// Instantiation (§4.5.4) and the embedder's helpers of the specification's
// appendix (A.1): imports matched against the module's import types
// (§4.5.2, with the subtyping of 3.0), every runtime object allocated on
// the JS heap, constant expressions evaluated, active segments applied in
// order, the start function run.

#include "wasm/Machine.h"

#include <string>
#include <vector>

namespace sashfold::wasm {

struct InstantiateResult {
    enum class Status : std::uint8_t { Ok, LinkError, Trap, Exception };
    Status status = Status::Ok;
    Instance* instance = nullptr; // set when Ok; also when a trap left a partly initialized one
    std::string message;
};

InstantiateResult instantiate(Machine&, std::shared_ptr<Module const> const&, std::vector<ExternValue> const& imports);

// The export of that name, if there is one.
std::optional<ExternValue> find_export(Instance&, std::string_view name);

// A host function of a canonical function type.
FunctionInstance* make_host_function(js::Heap&, std::uint32_t type_id, HostCall, js::Cell* data);

// The canonical id of a function type built by the host ([params] -> [results]).
std::uint32_t function_type(std::vector<ValType> params, std::vector<ValType> results);

// §4.5.2 extern subtyping: whether `value` may be given for an import of `import`'s type.
bool import_matches(Import const& import, ExternValue const& value, std::string& why);

} // namespace sashfold::wasm
