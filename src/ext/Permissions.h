#pragma once

// What an extension asks to be allowed to do, in the words a reader is
// shown before adding it: one line for the sites it reads and changes, and
// one for each permission that reaches beyond its own pages. A permission
// that reaches nowhere a reader would mind (storage, alarms, its own menu
// entries) has no line, as in both stores.

#include "ext/Manifest.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold {
class JsonValue;
}

namespace sashfold::ext {

std::vector<std::string> permission_warnings(Manifest const& manifest);

// Permissions and sites together, as the permissions API passes them: what
// an extension has, what it asks for while it runs, or what it gives back.
struct Access {
    std::vector<std::string> permissions;
    std::vector<MatchPattern> origins;

    bool empty() const { return permissions.empty() && origins.empty(); }
};

// {"permissions":[...],"origins":[...]}, either of them left out; nullopt,
// with the reason, where an origin is no match pattern.
std::optional<Access> read_access(JsonValue const& from, std::string& problem);
std::string access_json(Access const& access);
// What a manifest has without asking.
Access access_of(Manifest const& manifest);
bool holds(Manifest const& manifest, Access const& wanted);
// The part of `wanted` the extension does not have yet.
Access missing_from(Manifest const& manifest, Access const& wanted);
// Whether the manifest names `wanted` among what may be asked for later (or
// has it already); if it does not, the first thing it leaves out.
std::optional<std::string> not_offered(Manifest const& manifest, Access const& wanted);
// What the reader is told that `access` lets an extension do. Empty for what
// both browsers grant without a question.
std::vector<std::string> access_warnings(Access const& access);

}
