// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Standalone host test: c++ -std=c++20 -Isrc tools/hardware-strict/transfers.cpp -o /tmp/strict-transfers
#include <cassert>
#include "video_core/strict_transfers.h"

int main() {
    using namespace VideoCore::StrictTransfers;
    constexpr bool no_ppf[5][5] = {
        {false, false, false, false, false}, {true, false, true, true, true},
        {true, true, false, false, false},   {true, true, false, false, false},
        {true, true, false, false, false},
    };
    for (u32 in = 0; in < 5; ++in) {
        for (u32 out = 0; out < 5; ++out) {
            const u32 flags = in << 8 | out << 12;
            assert(NoDisplayCompletion(flags) == no_ppf[in][out]);
            assert(NoDisplayCompletion(flags | 0x22) == no_ppf[in][out]);
            assert(!NoDisplayCompletion(flags | 2)); // undocumented linear -> tiled
            assert(!NoDisplayCompletion(flags | 8)); // texture copy overrides formats
        }
    }
    static_assert(NoDisplayCompletion(0x1200) && !NoDisplayCompletion(0x2200));
    static_assert(NoTextureCompletion(15, 0, 0, 8) && !NoTextureCompletion(16, 0, 0, 8));
    static_assert(NoTextureCompletion(191, 0x10001, 0, 12));
    static_assert(!NoTextureCompletion(192, 0x10001, 0, 12));
    static_assert(NoTextureCompletion(192, 0, 0x10000, 12));
    static_assert(!NoTextureCompletion(192, 0, 0x10000, 8)); // gap flag missing: uncertain
    static_assert(FillBusyMask(true, true) == (PSC0 | PSC1));
    static_assert(IsBusy(PPF, PPF, false) && !IsBusy(PPF, PSC0, false));
    static_assert(IsBusy(PPF, PSC0, true) && !IsBusy(0, PPF, true));
    static_assert(CompletedMask(PSC0 | PSC1 | PPF, true, PSC0) == PPF);
    static_assert(CompletedMask(PSC0 | PSC1 | PPF, false, PSC0) == (PSC1 | PPF));
    static_assert(CompletedMask(PPF, false, 0) == PPF);
}
