// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include "common/strict_diagnostics.h"

namespace Pica::StrictExtent {

inline bool Enabled() {
    static const bool enabled = Common::StrictFlag("AZAHAR_STRICT_EXTENT"); // not part of ALL
    return enabled;
}

struct Viewport {
    float half_x, half_y, x, y;

    bool MayReachLimit() const {
        return x + std::max(0.f, 2 * half_x) >= 1024 || y + std::max(0.f, 2 * half_y) >= 1024;
    }
};

using Position = std::array<float, 4>;
using WindowPoint = std::array<float, 2>;

// Position-only homogeneous clipping, in the same plane order as the software
// rasterizer. The original triangle is either passed unchanged to the backend
// or rejected; clipping does not interpolate or modify any rendering attributes.
inline std::optional<WindowPoint> FindLimitVertex(const Viewport& vp,
                                                  const std::array<Position, 3>& triangle,
                                                  const Position* user_plane = nullptr) {
    constexpr std::array<Position, 7> planes{{
        {-1, 0, 0, 1}, {1, 0, 0, 1}, {0, -1, 0, 1}, {0, 1, 0, 1},
        {0, 0, -1, 0}, {0, 0, 1, 1}, {0, 0, 0, 1},
    }};
    constexpr float epsilon_z = 0.00000001f;
    constexpr float min_w = 0.00001f;
    std::array<Position, 11> polygon{}; // at most triangle + one vertex per plane
    std::copy(triangle.begin(), triangle.end(), polygon.begin());
    size_t count = triangle.size();
    for (size_t p = 0; p < planes.size() + (user_plane != nullptr); ++p) {
        const auto& plane = p == planes.size() ? *user_plane : planes[p];
        const auto distance = [&](const Position& v) {
            return v[0] * plane[0] + v[1] * plane[1] + v[2] * plane[2] +
                   (v[3] - (p == 6 ? min_w : 0)) * plane[3];
        };
        std::array<Position, 11> next{};
        size_t n = 0;
        auto prev = polygon[count - 1];
        float prev_d = distance(prev);
        for (size_t i = 0; i < count; ++i) {
            const auto& cur = polygon[i];
            const float d = distance(cur);
            const bool inside = d >= -epsilon_z;
            if (inside != (prev_d >= -epsilon_z)) {
                if (n == next.size()) {
                    return std::nullopt;
                }
                const float t = prev_d / (prev_d - d);
                auto& v = next[n++];
                for (size_t j = 0; j < v.size(); ++j) {
                    v[j] = cur[j] * t + prev[j] * (1 - t);
                }
                if (p < 4) {
                    v[p / 2] = (p % 2 == 0 ? v[3] : -v[3]);
                }
            }
            if (inside) {
                if (n == next.size()) {
                    return std::nullopt;
                }
                next[n++] = cur;
            }
            prev = cur;
            prev_d = d;
        }
        if (n < 3) {
            return std::nullopt;
        }
        polygon = next;
        count = n;
    }
    for (size_t i = 0; i < count; ++i) {
        const auto& v = polygon[i];
        if (!(v[3] > 0)) {
            continue;
        }
        const float x = (v[0] / v[3] + 1) * vp.half_x + vp.x;
        const float y = (v[1] / v[3] + 1) * vp.half_y + vp.y;
        if (std::isfinite(x) && std::isfinite(y) && (x >= 1024 || y >= 1024)) {
            return WindowPoint{x, y};
        }
    }
    return std::nullopt;
}

} // namespace Pica::StrictExtent
