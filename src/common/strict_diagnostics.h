// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <cstdlib>
#include <string_view>

namespace Common {

inline bool StrictFlag(const char* name) {
    const char* value = std::getenv(name);
    return value && std::string_view{value} == "1";
}

// Cache this result at the call site. Diagnostic settings are startup-only.
inline bool StrictDiagnosticEnabled(const char* name) {
    static const bool all = StrictFlag("AZAHAR_STRICT_ALL");
    return all || StrictFlag(name);
}

} // namespace Common
