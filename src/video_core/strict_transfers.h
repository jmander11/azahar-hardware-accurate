// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include "common/common_types.h"
#include "common/strict_diagnostics.h"

namespace VideoCore::StrictTransfers {

inline bool Enabled() {
    static const bool enabled = Common::StrictDiagnosticEnabled("AZAHAR_STRICT_TRANSFERS");
    return enabled;
}

// 3dbrew GPU/External_Registers: the tiled-to-linear and tiled-to-tiled
// conversion tables agree. Linear-to-tiled is not covered by those tables.
constexpr bool NoDisplayCompletion(u32 flags) {
    if ((flags & 8) || ((flags & 2) && !(flags & 0x20))) {
        return false;
    }
    const u32 input = (flags >> 8) & 7;
    const u32 output = (flags >> 12) & 7;
    if (input > 4 || output > 4) {
        return false;
    }
    return (input == 1 && output != 1) || (input >= 2 && output < 2);
}

constexpr const char* NoTextureCompletion(u32 size, u32 input, u32 output, u32 flags) {
    const bool input_gap = (input >> 16) != 0;
    const bool output_gap = (output >> 16) != 0;
    if (size < 16) {
        return "texture-size-below-16";
    }
    // The documented gap-mode rules apply when gaps are enabled.
    if ((flags & 4) && (input_gap || output_gap)) {
        if ((input_gap && !(input & 0xffff)) || (output_gap && !(output & 0xffff))) {
            return "texture-zero-gap-line-width";
        }
        if (size < 192) {
            return "texture-gap-size-below-192";
        }
    }
    return nullptr;
}

constexpr u8 PSC0 = 1;
constexpr u8 PSC1 = 2;
constexpr u8 PPF = 4;

constexpr u8 FillBusyMask(bool first, bool second) {
    return (first ? PSC0 : 0) | (second ? PSC1 : 0);
}

constexpr u8 CompletedMask(u8 busy, u8 both_fill, u8 irq) {
    // A paired fill is retired by its one relay interrupt (PSC0).
    return busy & ~(irq == PSC0 && both_fill ? PSC0 | PSC1 : irq);
}

constexpr bool IsBusy(u8 busy, u8 resource, bool any) {
    return (busy & (any ? 0xff : resource)) != 0;
}

} // namespace VideoCore::StrictTransfers
