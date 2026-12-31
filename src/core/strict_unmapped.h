// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include "common/common_types.h"
#include "common/strict_diagnostics.h"

namespace Memory::StrictUnmapped {

inline bool Enabled() {
    static const bool enabled = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_UNMAPPED");
    return enabled;
}

// Check every page touched by an access. Return the first inaccessible byte,
// including zero if the requested extent wraps through the null page.
template <typename IsMapped>
constexpr std::optional<VAddr> FirstMissing(VAddr addr, size_t size, IsMapped is_mapped) {
    constexpr u32 page_size = 4096;
    while (size != 0) {
        if (addr < page_size || !is_mapped(addr)) {
            return addr;
        }
        const auto chunk = std::min<size_t>(size, page_size - (addr & (page_size - 1)));
        size -= chunk;
        addr += static_cast<VAddr>(chunk);
    }
    return std::nullopt;
}

// AZAHAR_STRICT_WRITE shares the CPU access callbacks.
inline bool WriteEnabled() {
    static const bool enabled = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_WRITE");
    return enabled;
}

[[noreturn]] inline void Fault(const char* access, VAddr pc, VAddr address, size_t size) {
    std::fprintf(stderr, "STRICT_UNMAPPED FAULT %s pc=%08x address=%08x size=%zu\n", access, pc,
                 address, size);
    std::fflush(stderr);
    std::abort();
}

inline void Warn(const char* access, VAddr pc, VAddr address, size_t size) {
    std::fprintf(stderr, "STRICT_UNMAPPED WARN %s pc=%08x address=%08x size=%zu\n", access, pc,
                 address, size);
    std::fflush(stderr);
}

} // namespace Memory::StrictUnmapped
