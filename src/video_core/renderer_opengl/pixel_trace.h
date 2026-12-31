// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Used on the emulation/GL thread.
#pragma once

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <glad/glad.h>

namespace PixelTrace {
struct Sample {
    std::array<GLubyte, 4> rgba{};
    GLuint depth{};
};

// No draw state, attachments, shader inputs or ordering are changed. Bind the draw
// FBO only to READ; its persistent read-buffer selection is not modified.
inline Sample Read(GLuint fbo, GLint x, GLint y, bool color, bool depth) {
    GLint read, pbo, swap;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pbo);
    glGetIntegerv(GL_PACK_SWAP_BYTES, &swap);
    constexpr std::array<GLenum, 4> names{GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS,
                                         GL_PACK_SKIP_PIXELS, GL_PACK_ALIGNMENT};
    std::array<GLint, names.size()> saved{};
    for (unsigned i = 0; i < names.size(); ++i) {
        glGetIntegerv(names[i], &saved[i]);
        glPixelStorei(names[i], i == 3 ? 1 : 0);
    }
    glPixelStorei(GL_PACK_SWAP_BYTES, GL_FALSE);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        std::abort();
    if (glGetError() != GL_NO_ERROR)
        std::abort(); // do not publish a zero-filled sample after a failed read
    Sample s;
    if (color) {
        GLint buffer;
        glGetIntegerv(GL_READ_BUFFER, &buffer);
        if (buffer != GL_COLOR_ATTACHMENT0)
            std::abort();
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, s.rgba.data());
    }
    if (depth)
        glReadPixels(x, y, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &s.depth);
    if (glGetError() != GL_NO_ERROR)
        std::abort();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read));
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pbo));
    glPixelStorei(GL_PACK_SWAP_BYTES, swap);
    for (unsigned i = 0; i < names.size(); ++i)
        glPixelStorei(names[i], saved[i]);
    return s;
}

struct Capture {
    static constexpr unsigned MaxPoints = 16, MaxDraws = 32768;
    const char* path = std::getenv("AZAHAR_PIXEL_TRACE_OUT");
    const char* arm = std::getenv("AZAHAR_PIXEL_TRACE_ARM");
    struct Point { int x, y; };
    std::array<Point, MaxPoints> points{};
    unsigned count{}, width{}, height{}, frame{}, ordinal{}, rows{}, armed_at{};
    bool configured{}, done{};
    std::FILE* out{};

    void Configure() {
        if (configured)
            return;
        configured = true;
        const char* size = std::getenv("AZAHAR_PIXEL_TRACE_SIZE");
        const char* pixels = std::getenv("AZAHAR_PIXEL_TRACE_POINTS");
        if (!size || !pixels || !arm)
            std::abort();
        // Bound decimal tokens before conversion, and reject any trailing input.
        const auto number = [](const char*& p) {
            unsigned n = 0, digits = 0;
            while (*p >= '0' && *p <= '9') {
                if (++digits > 5)
                    std::abort();
                n = n * 10 + static_cast<unsigned>(*p++ - '0');
            }
            if (!digits || n > 16384)
                std::abort();
            return n;
        };
        width = number(size);
        if (*size++ != 'x')
            std::abort();
        height = number(size);
        if (*size || !width || !height)
            std::abort();
        for (;;) {
            if (count == MaxPoints)
                std::abort();
            const int x = static_cast<int>(number(pixels));
            if (*pixels++ != ',')
                std::abort();
            const int y = static_cast<int>(number(pixels));
            for (unsigned i = 0; i < count; ++i)
                if (points[i].x == x && points[i].y == y)
                    std::abort();
            points[count++] = {x, y};
            if (!*pixels)
                break;
            if (*pixels++ != ';')
                std::abort();
        }
    }

    bool Active() const { return armed_at && !done; }

    // Invoked by the emulator swap/fence hook. A frame is a presentation
    // interval, not a guest frame ID. Ignore idle intervals before the first
    // eligible draw. The arm file is never modified.
    void Swap() {
        if (!path || done)
            return;
        ++frame;
        if (out) {
            const int n = std::fprintf(out, "E %u %u\n", ordinal, rows);
            if (n < 0 || std::fclose(out) != 0)
                std::abort();
            out = nullptr;
            done = true;
            return;
        }
        ordinal = 0;
        if (armed_at) {
            if (frame - armed_at >= 120) {
                std::fputs("PIXEL_TRACE: no eligible draw in 120 presentation intervals\n", stderr);
                done = true;
            }
            return;
        }
        Configure();
        auto* trigger = std::fopen(arm, "r");
        if (!trigger) {
            if (errno != ENOENT)
                std::abort();
            return;
        }
        std::fclose(trigger);
        armed_at = frame;
    }

    void Open() {
        out = std::fopen(path, "wx"); // refuse stale/reused output
        if (!out || std::fprintf(out, "PIXEL_TRACE 1 %u %u %u %u\n",
                                 frame, width, height, count) < 0)
            std::abort();
        for (unsigned i = 0; i < count; ++i)
            if (std::fprintf(out, "P %d %d\n", points[i].x, points[i].y) < 0)
                std::abort();
    }
};

inline Capture capture;

struct Draw {
    GLuint fbo, color_addr, depth_addr;
    unsigned vertices, topology, depth_func;
    bool color, depth, indexed, accelerated, depth_test, depth_mask, blend;
    unsigned blend_eq_rgb, blend_eq_a, src_rgb, dst_rgb, src_a, dst_a, color_mask;
    std::array<Sample, Capture::MaxPoints> before{};
    unsigned active{};

    void Begin(unsigned w, unsigned h, bool shadow, unsigned left, unsigned bottom,
               unsigned right, unsigned top) {
        if (!capture.Active())
            return;
        if (++capture.ordinal > Capture::MaxDraws)
            std::abort();
        if (w != capture.width || h != capture.height || shadow || (!color && !depth))
            return;
        for (unsigned i = 0; i < capture.count; ++i) {
            const auto [x, y] = capture.points[i];
            const auto ux = static_cast<unsigned>(x), uy = static_cast<unsigned>(y);
            if (ux < left || ux >= right || uy < bottom || uy >= top)
                continue;
            if (!capture.out)
                capture.Open();
            active |= 1u << i;
            before[i] = Read(fbo, x, y, color, depth);
        }
    }

    void End(bool succeeded) const {
        for (unsigned i = 0; i < capture.count && active; ++i) {
            if (!(active & (1u << i)))
                continue;
            const auto [x, y] = capture.points[i];
            const auto after = Read(fbo, x, y, color, depth);
            const auto bytes = [](const Sample& s) {
                unsigned rgba = 0;
                for (auto byte : s.rgba)
                    rgba = (rgba << 8) | byte;
                return rgba;
            };
            if (std::fprintf(capture.out,
                  "D %u %u %u %u %u %u %u %d %d %d %d %d %d %d %u %d %d %u %u %u %u %u %u %u %u %u %u %u\n",
                  capture.ordinal, i, fbo, color_addr, depth_addr, vertices, topology,
                  indexed, accelerated, succeeded, color, depth, depth_test, depth_mask,
                  depth_func, blend, 0, blend_eq_rgb, blend_eq_a, src_rgb, dst_rgb, src_a, dst_a,
                  color_mask, bytes(before[i]), bytes(after), before[i].depth, after.depth) < 0)
                std::abort();
            ++capture.rows;
        }
    }
};
} // namespace PixelTrace
