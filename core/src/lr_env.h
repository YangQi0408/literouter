// Environment lookups that survive the literouter -> gale rename.
//
// Every GALE_* variable has a pre-rename LITEROUTER_* spelling, and an install
// that upgrades in place still has the old names exported in a shell profile or
// a unit file. Reading both means the upgrade does not silently start using a
// different config file or a different CA bundle.
#pragma once

#include <cstdlib>

namespace gale {

// GALE_<suffix> first, then LITEROUTER_<suffix>. Empty counts as unset, which
// is the same rule the single-variable reads used.
inline const char *envCompat(const char *name, const char *legacy) {
    for (const char *key : {name, legacy}) {
        if (const char *value = std::getenv(key); value != nullptr && *value != '\0') {
            return value;
        }
    }
    return nullptr;
}

} // namespace gale
