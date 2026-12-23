// The backend that draws into an array: the reference that other backends are compared with, and the run on the PC.
//
// The rules the hardware description does not fix, so that another backend can follow them:
// - u, v and the colours of a triangle are the exact linear value at the pixel (integer coordinates) rounded to the nearest, halves up.
// - A line has max(|dx|, |dy|) steps; place and colour at each are rounded the same way, so it does not matter which end comes first.
// - A triangle with exact points is a matter of floating point: another backend may differ in single pixels at the edges and in a step.
// - A copy goes row by row from the top, each row read whole before it is written.
#pragma once
#include <cstdint>
#include <vector>

#include "gpu.h"

struct SoftGpu : GpuBackend {
    uint16_t vram[1024 * 512] = {};
    int frames = 0;                 // calls of present()
    GpuDisplay display = {};        // what the last one asked to show

    void triangle(const GpuStyle &s, const GpuVertex v[3]) override;
    void rect(const GpuStyle &s, const GpuVertex &corner, int w, int h) override;
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override;
    void fill(int x, int y, int w, int h, uint16_t colour) override;
    void upload(int x, int y, int w, int h, const uint16_t *pixels) override;
    void copy(int from_x, int from_y, int x, int y, int w, int h) override;
    void read(int x, int y, int w, int h, uint16_t *pixels) override;
    void present(const GpuDisplay &d) override;

    // To look at what a phone shows: from now on all is also drawn scale times as large, into an array of its own. 1 ends it.
    void enlarge(int scale);

    // A PNG of the picture as `d` shows it, or of the whole of VRAM. false if the file cannot be written.
    bool write_png(const char *path, const GpuDisplay &d) const;
    bool write_vram_png(const char *path) const;

private:
    uint16_t &at(int x, int y) { return vram[(y & 511) * 1024 + (x & 1023)]; }
    uint16_t texel(const GpuStyle &s, int u, int v);
    void exact_triangle(const GpuStyle &s, const GpuVertex v[3], int size);
    void pixel(const GpuStyle &s, int x, int y, int r, int g, int b, int u, int v, uint16_t *to = nullptr, int haze = 0);
    uint16_t &large_at(int x, int y) { return large[(size_t)(y & (512 * scale - 1)) * 1024 * scale + (x & (1024 * scale - 1))]; }
    void block(const GpuStyle &s, int x, int y, int r, int g, int b, int u, int v);     // the same pixel in the large one
    void block(int x, int y);                                                           // as it is in VRAM

    int scale = 1;                  // a power of two
    std::vector<uint16_t> large;
};
