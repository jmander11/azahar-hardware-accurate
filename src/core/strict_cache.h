// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <memory>
#include "common/common_types.h"
#include "common/strict_diagnostics.h"

namespace Memory {

inline const bool strict_cache_stop = Common::StrictFlag("AZAHAR_STRICT_CACHE_STOP");
inline const bool strict_cache_enabled =
    strict_cache_stop || Common::StrictDiagnosticEnabled("AZAHAR_STRICT_CACHE");

enum class CacheDiagnosticOp { CpuRead, CpuWrite, DeviceRead, DeviceWrite, Clean, Invalidate, Flush };

// A may-be-resident model, not a simulation of the ARM11 cache. The backing
// bytes are never modified here. Physical offsets key the state across aliases.
class CacheLineDiagnostics {
public:
    static constexpr u32 LineSize = 32;
    struct Hits {
        u32 first = 0;
        u32 count = 0;
    };

    explicit CacheLineDiagnostics(u32 size_)
        : size(size_), lines(std::make_unique<u8[]>((size + LineSize - 1) / LineSize)) {}

    Hits Access(u32 offset, u32 length, CacheDiagnosticOp op) {
        Hits hits;
        if (offset >= size || length == 0) {
            return hits;
        }
        const u32 end = offset + std::min(length, size - offset);
        for (u32 line = offset / LineSize; line <= (end - 1) / LineSize; ++line) {
            auto& state = lines[line];
            bool hit = false;
            switch (op) {
            case CacheDiagnosticOp::CpuRead:
                hit = (state & Stale) != 0;
                state |= Resident;
                break;
            case CacheDiagnosticOp::CpuWrite:
                if (offset <= line * LineSize && end >= (line + 1) * LineSize) {
                    state &= ~Stale;
                }
                state |= Resident | Dirty;
                break;
            case CacheDiagnosticOp::DeviceRead:
                hit = (state & Dirty) != 0;
                break;
            case CacheDiagnosticOp::DeviceWrite:
                if (state & Resident) {
                    state |= Stale;
                }
                break;
            case CacheDiagnosticOp::Clean:
                state &= ~Dirty;
                break;
            case CacheDiagnosticOp::Invalidate:
            case CacheDiagnosticOp::Flush:
                state = 0;
                break;
            }
            if (hit) {
                if (hits.count == 0) {
                    hits.first = line * LineSize;
                }
                ++hits.count;
            }
        }
        return hits;
    }

private:
    enum : u8 { Resident = 1, Dirty = 2, Stale = 4 };
    u32 size;
    std::unique_ptr<u8[]> lines;
};

} // namespace Memory
