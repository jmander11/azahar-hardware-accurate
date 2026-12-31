// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Standalone host test: c++ -std=c++20 -Isrc tools/hardware-strict/unmapped.cpp -o /tmp/strict-unmapped
#include <cassert>
#include "core/strict_unmapped.h"

int main(int argc, char**) {
    using namespace Memory::StrictUnmapped;
    const auto mapped = [](VAddr addr) {
        return (addr >= 0x1000 && addr < 0x2000) || addr >= 0xfffff000;
    };
    static_assert(FirstMissing(0, 1, mapped) == 0);
    static_assert(FirstMissing(0xffc, 8, mapped) == 0xffc);
    static_assert(FirstMissing(0x1ffc, 8, mapped) == 0x2000);
    static_assert(FirstMissing(0xfffffffc, 8, mapped) == 0);
    static_assert(!FirstMissing(0x1ffc, 4, mapped));
    static_assert(!FirstMissing(0, 0, mapped));
    if (argc == 2 && Enabled()) {
        Fault("read", 0x100004, *FirstMissing(0x1ffc, 8, mapped), 8);
    }
    assert(!FirstMissing(0xfffffffc, 4, mapped));
}
