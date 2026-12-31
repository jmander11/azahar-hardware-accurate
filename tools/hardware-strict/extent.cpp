// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Standalone host test: c++ -std=c++20 -Isrc tools/hardware-strict/extent.cpp -o /tmp/strict-extent
#include <cassert>
#include "video_core/pica/strict_extent.h"

int main() {
    using namespace Pica::StrictExtent;
    const Viewport wide{512, 128, 0, 0};
    const Viewport portrait{128, 512, 0, 0};
    const Viewport offset{256, 128, 512, 0};
    const Viewport smaller{508, 128, 0, 0};
    assert(wide.MayReachLimit() && portrait.MayReachLimit() && offset.MayReachLimit());
    assert(!smaller.MayReachLimit());

    const Position a{-1, -1, -0.5, 1};
    const Position b{1, -1, -0.5, 1};
    const Position c{-1, 1, -0.5, 1};
    assert(FindLimitVertex(wide, {a, b, c})->at(0) == 1024);
    assert(FindLimitVertex(portrait, {a, b, c})->at(1) == 1024);
    assert(FindLimitVertex(offset, {a, b, c})->at(0) == 1024);
    assert(!FindLimitVertex(smaller, {a, b, c}));
    assert(!FindLimitVertex(wide, {a, {0.984375f, -1, -0.5, 1}, c})); // x = 1016
    assert(FindLimitVertex(wide, {a, {1.5, -1, -0.5, 1}, c})->at(0) == 1024);
    const Position clip_at_center{-1, 0, 0, 0};
    assert(!FindLimitVertex(wide, {a, b, c}, &clip_at_center));
    assert(!FindLimitVertex(wide, {{Position{2, 0, -0.5, 1}, {3, -1, -0.5, 1}, {3, 1, -0.5, 1}}}));
}
