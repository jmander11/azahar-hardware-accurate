// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Opt-in host-side trace of texture filter state. No guest IO.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>

namespace TextureTrace {
inline FILE* trace;
inline unsigned frame, rows;
inline bool attempted;
inline std::unordered_map<std::uint64_t, std::uint64_t> fingerprints;
constexpr unsigned kFrames = 8;
constexpr unsigned kMaxRows = 100000;

// Hash 32 evenly spaced eight-byte words of native mip 0. A reader can match
// (format, width, height, hash) to a known texture; texels are never written.
template<class Memory>
std::uint64_t Fingerprint(Memory& memory, unsigned addr, unsigned size) {
    if (size < 8 || !memory.IsValidPhysicalAddress(addr) ||
        !memory.IsValidPhysicalAddress(addr + size - 1)) return 0;
    const std::uint64_t key = (std::uint64_t(addr) << 32) | size;
    if (const auto it = fingerprints.find(key); it != fingerprints.end()) return it->second;
    const auto* p = memory.GetPhysicalPointer(addr);
    if (!p) return 0;
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < 32; ++i) {
        const unsigned base = ((size - 8) / 8 * i / 31) * 8;
        for (unsigned j = 0; j < 8; ++j) h = (h ^ p[base + j]) * 0x100000001b3ULL;
    }
    if (fingerprints.size() < 4096) fingerprints.emplace(key, h);
    return h;
}

template<class Memory, class Texturing>
void Draw(Memory& memory, const Texturing& texturing, unsigned vertices) {
    if (!trace || !vertices || rows >= kMaxRows) return;
    unsigned unit = 0;
    for (const auto& tex : texturing.GetTextures()) {
        const auto& c = tex.config;
        const unsigned u = unit++, fmt = unsigned(tex.format), w = c.width, h = c.height;
        if (!tex.enabled || (u == 0 && unsigned(c.type.Value()) != 0) || !w || !h) continue;
        const unsigned bpp = fmt == 12 ? 4 : (fmt == 13 || fmt == 9) ? 8 : 0;
        if (!bpp || w > 1024 || h > 1024 || (w & 7) || (h & 7)) continue;
        const unsigned addr = c.GetPhysicalAddress();
        const auto hash = Fingerprint(memory, addr, w*h*bpp/8);
        std::fprintf(trace, "D %u %u %u %u %u %u %016llx %u %u %u %d %u %u\n", frame, u, vertices,
            addr, fmt, w, (unsigned long long)hash, h, unsigned(c.min_filter.Value()),
            unsigned(c.mag_filter.Value()), int(c.lod.bias.Value()),
            unsigned(c.mip_filter.Value()), unsigned(c.lod.max_level.Value()));
        if (++rows == kMaxRows) return;
    }
}

// SetBufferSwap on the emulated GPU, not an RPC request in wall time. The
// arm file starts the trace. The first boundary opens a window; next eight
// successive top swaps seal the corresponding PICA draws and LCD bytes.
template<class Readback>
void TopSwap(unsigned width, unsigned stride, unsigned format, unsigned addr, Readback readback) {
    const char* dir = std::getenv("AZAHAR_TEXTURE_TRACE");
    if (!dir || width != 800 || stride != 720 || (format & 7u) != 1u) return;
    const auto folder = std::string(dir) + '/';
    if (!trace) {
        if (attempted) return;
        auto* arm = std::fopen((folder + "arm").c_str(), "rb");
        if (!arm) return;
        std::fclose(arm);
        attempted = true;
        trace = std::fopen((folder + "draws.txt").c_str(), "wx");
        if (trace) std::fputs("TEXTURE_TRACE 1\n", trace);
        return;
    }
    const auto path = folder + "top-" + std::to_string(frame) + ".bgr";
    const auto bytes = stride * width;
    const auto* p = readback(addr, bytes);
    bool ok = false;
    if (auto* out = p ? std::fopen(path.c_str(), "wbx") : nullptr) {
        ok = std::fwrite(p, 1, bytes, out) == bytes;
        ok = std::fclose(out) == 0 && ok;
    }
    std::fprintf(trace, "F %u %u\n", frame, unsigned(ok));
    fingerprints.clear();
    if (++frame == kFrames) {
        std::fprintf(trace, "END %u %u\n", frame, rows);
        std::fclose(trace);
        trace = nullptr;
    }
}
}
