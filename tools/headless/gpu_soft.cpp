#include "gpu_soft.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {
const int8_t dither_table[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};

// floor(n / d) for d > 0 and any sign of n
int floor_div(int n, int d) { return n / d - (n % d < 0); }

struct Area { int x0, y0, x1, y1; };    // inclusive

// The drawing area within VRAM, cut down to the box of the primitive.
Area clipped(const GpuStyle &s, int x0, int y0, int x1, int y1, int size = 1)
{
    return {std::max({x0, s.clip_x0 * size, 0}), std::max({y0, s.clip_y0 * size, 0}), std::min({x1, s.clip_x1 * size + size - 1, 1024 * size - 1}),
            std::min({y1, s.clip_y1 * size + size - 1, 512 * size - 1})};
}

uint16_t blend(int mode, uint16_t back, uint16_t front)
{
    uint16_t out = 0;
    for (int shift = 0; shift < 15; shift += 5) {
        int b = back >> shift & 31, f = front >> shift & 31;
        int c = mode == 0 ? (b + f) >> 1 : mode == 1 ? b + f : mode == 2 ? b - f : b + (f >> 2);
        out |= (uint16_t)(std::min(std::max(c, 0), 31) << shift);
    }
    return out;
}
}

uint16_t SoftGpu::texel(const GpuStyle &s, int u, int v)
{
    u = (u & ~(s.window_mask_x * 8)) | ((s.window_x & s.window_mask_x) * 8);
    v = (v & ~(s.window_mask_y * 8)) | ((s.window_y & s.window_mask_y) * 8);
    u &= 255;
    v &= 255;
    if (s.depth == 0) {
        int index = at(s.page_x + u / 4, s.page_y + v) >> (u % 4 * 4) & 15;
        return at(s.clut_x + index, s.clut_y);
    }
    if (s.depth == 1) {
        int index = at(s.page_x + u / 2, s.page_y + v) >> (u % 2 * 8) & 255;
        return at(s.clut_x + index, s.clut_y);
    }
    return at(s.page_x + u, s.page_y + v);
}

// One pixel inside the drawing area. r, g, b have 8 bits.
void SoftGpu::pixel(const GpuStyle &s, int x, int y, int r, int g, int b, int u, int v, uint16_t *target, int haze)
{
    uint16_t &to = target ? *target : at(x, y);
    if (s.check_mask && (to & 0x8000))
        return;
    bool semi = s.semi;
    uint16_t colour, mask = 0, t = 0;
    if (s.textured) {
        t = texel(s, u, v);
        if (t == 0)
            return;
        mask = t & 0x8000;
        semi = semi && mask;
    }
    if (s.textured && s.raw_texture && !haze) {
        colour = t & 0x7FFF;
    } else {
        if (s.textured) {
            // texel * colour / 128, kept with 3 more bits than VRAM has, so that dithering works on it
            if (s.raw_texture)
                r = g = b = 128;
            r = (t & 31) * r >> 4;
            g = (t >> 5 & 31) * g >> 4;
            b = (t >> 10 & 31) * b >> 4;
        }
        if (haze) {             // what is added or taken away gets less, it does not get the haze's colour
            const bool gives = !semi || s.blend == 0;
            auto hidden = [&](int c, int i) { return (std::min(c, 255) * (255 - haze) + (gives ? s.haze[i] : 0) * haze + 127) / 255; };
            r = hidden(r, 0), g = hidden(g, 1), b = hidden(b, 2);
        }
        int d = s.dither ? dither_table[y & 3][x & 3] : 0;
        auto five = [d](int c) { return std::min(std::max(c + d, 0), 255) >> 3; };
        colour = (uint16_t)(five(r) | five(g) << 5 | five(b) << 10);
    }
    if (semi)
        colour = blend(s.blend, to, colour);
    to = (uint16_t)(colour | mask | (s.set_mask ? 0x8000 : 0));
}

void SoftGpu::exact_triangle(const GpuStyle &s, const GpuVertex v[3], int size)
{
    double x[3], y[3], area = 0;
    for (int i = 0; i < 3; i++)
        x[i] = v[i].exact.x * size, y[i] = v[i].exact.y * size;
    auto edge = [&](int a, int b, double px, double py) { return (x[b] - x[a]) * (py - y[a]) - (y[b] - y[a]) * (px - x[a]); };
    area = edge(0, 1, x[2], y[2]);
    if (area == 0)
        return;
    double turn = area < 0 ? -1 : 1;
    Area box = clipped(s, (int)std::floor(std::min({x[0], x[1], x[2]})), (int)std::floor(std::min({y[0], y[1], y[2]})),
                       (int)std::ceil(std::max({x[0], x[1], x[2]})), (int)std::ceil(std::max({y[0], y[1], y[2]})), size);
    for (int py = box.y0; py <= box.y1; py++)
        for (int px = box.x0; px <= box.x1; px++) {
            double w[3], sum = 0;
            bool inside = true;
            for (int i = 0; i < 3 && inside; i++) {
                int a = (i + 1) % 3, b = (i + 2) % 3;
                w[i] = turn * edge(a, b, px + 0.5, py + 0.5);
                double dx = turn * (x[b] - x[a]), dy = turn * (y[b] - y[a]);
                inside = w[i] > 0 || (w[i] == 0 && (dy < 0 || (dy == 0 && dx > 0)));
                w[i] /= v[i].exact.z;
                sum += w[i];
            }
            if (!inside)
                continue;
            auto mix = [&](double a, double b, double c) { return (int)std::floor((w[0] * a + w[1] * b + w[2] * c) / sum + 0.5); };
            pixel(s, px, py, mix(v[0].r, v[1].r, v[2].r), mix(v[0].g, v[1].g, v[2].g), mix(v[0].b, v[1].b, v[2].b),
                  mix(v[0].fine_u(), v[1].fine_u(), v[2].fine_u()), mix(v[0].fine_v(), v[1].fine_v(), v[2].fine_v()),
                  size > 1 ? &large_at(px, py) : nullptr, mix(v[0].haze, v[1].haze, v[2].haze));
        }
}

void SoftGpu::triangle(const GpuStyle &s, const GpuVertex v[3])
{
    if (scale > 1) {
        GpuVertex w[3] = {v[0], v[1], v[2]};
        if (v[0].exact.z <= 0)
            for (GpuVertex &p : w)
                p.exact = {(float)p.x, (float)p.y, 1};
        exact_triangle(s, w, scale);
    }
    if (v[0].exact.z > 0)
        return exact_triangle(s, v, 1);
    const GpuVertex *a = &v[0], *b = &v[1], *c = &v[2];
    int area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0)
        return;
    if (area < 0) {
        std::swap(b, c);
        area = -area;
    }
    // Edge i is the one opposite vertex i; its function is the vertex's weight, not negative inside.
    const GpuVertex *p[3] = {a, b, c};
    int dx[3], dy[3], least[3];
    for (int i = 0; i < 3; i++) {
        const GpuVertex *from = p[(i + 1) % 3], *to = p[(i + 2) % 3];
        dx[i] = to->x - from->x;
        dy[i] = to->y - from->y;
        // a pixel on a top or a left edge belongs to the triangle, one on a right or a bottom edge does not
        least[i] = dy[i] < 0 || (dy[i] == 0 && dx[i] > 0) ? 0 : 1;
    }
    Area box = clipped(s, std::min({a->x, b->x, c->x}), std::min({a->y, b->y, c->y}), std::max({a->x, b->x, c->x}),
                       std::max({a->y, b->y, c->y}));
    for (int y = box.y0; y <= box.y1; y++)
        for (int x = box.x0; x <= box.x1; x++) {
            int w[3];
            bool inside = true;
            for (int i = 0; i < 3 && inside; i++) {
                const GpuVertex *from = p[(i + 1) % 3];
                w[i] = dx[i] * (y - from->y) - dy[i] * (x - from->x);
                inside = w[i] >= least[i];
            }
            if (!inside)
                continue;
            auto mix = [&](int va, int vb, int vc) {
                return (int)((2 * ((int64_t)w[0] * va + (int64_t)w[1] * vb + (int64_t)w[2] * vc) + area) / (2 * (int64_t)area));
            };
            pixel(s, x, y, mix(a->r, b->r, c->r), mix(a->g, b->g, c->g), mix(a->b, b->b, c->b), mix(a->u, b->u, c->u),
                  mix(a->v, b->v, c->v), nullptr, mix(a->haze, b->haze, c->haze));
        }
}

void SoftGpu::rect(const GpuStyle &s, const GpuVertex &corner, int w, int h)
{
    Area box = clipped(s, corner.x, corner.y, corner.x + w - 1, corner.y + h - 1);
    for (int y = box.y0; y <= box.y1; y++)
        for (int x = box.x0; x <= box.x1; x++) {
            block(s, x, y, corner.r, corner.g, corner.b, (corner.u + x - corner.x) & 255, (corner.v + y - corner.y) & 255);
            pixel(s, x, y, corner.r, corner.g, corner.b, (corner.u + x - corner.x) & 255, (corner.v + y - corner.y) & 255);
        }
}

void SoftGpu::line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b)
{
    int steps = std::max(std::abs(b.x - a.x), std::abs(b.y - a.y));
    Area box = clipped(s, std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
    for (int i = 0; i <= steps; i++) {
        auto mix = [&](int from, int to) { return steps ? from + floor_div(2 * i * (to - from) + steps, 2 * steps) : from; };
        int x = mix(a.x, b.x), y = mix(a.y, b.y);
        if (x >= box.x0 && x <= box.x1 && y >= box.y0 && y <= box.y1) {
            block(s, x, y, mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b), 0, 0);
            pixel(s, x, y, mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b), 0, 0);
        }
    }
}

void SoftGpu::fill(int x, int y, int w, int h, uint16_t colour)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            at(x + i, y + j) = colour, block(x + i, y + j);
}

void SoftGpu::upload(int x, int y, int w, int h, const uint16_t *pixels)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            at(x + i, y + j) = pixels[(size_t)j * w + i], block(x + i, y + j);
}

void SoftGpu::copy(int from_x, int from_y, int x, int y, int w, int h)
{
    std::vector<uint16_t> row((size_t)w);
    for (int j = 0; j < h; j++) {
        read(from_x, from_y + j, w, 1, row.data());
        upload(x, y + j, w, 1, row.data());
    }
}

void SoftGpu::enlarge(int by)
{
    scale = by;
    large.assign(by > 1 ? (size_t)1024 * 512 * by * by : 0, 0);
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            block(x, y);
}

void SoftGpu::block(int x, int y)
{
    for (int j = 0; scale > 1 && j < scale; j++)
        for (int i = 0; i < scale; i++)
            large_at((x & 1023) * scale + i, (y & 511) * scale + j) = at(x, y);
}

void SoftGpu::block(const GpuStyle &s, int x, int y, int r, int g, int b, int u, int v)
{
    for (int j = 0; scale > 1 && j < scale; j++)
        for (int i = 0; i < scale; i++)
            pixel(s, x, y, r, g, b, u, v, &large_at(x * scale + i, y * scale + j));
}

void SoftGpu::read(int x, int y, int w, int h, uint16_t *pixels)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            pixels[(size_t)j * w + i] = at(x + i, y + j);
}

void SoftGpu::present(const GpuDisplay &d)
{
    display = d;
    frames++;
}

// ---- PNG ------------------------------------------------------------------
namespace {
void put32(std::string &out, uint32_t v)
{
    for (int shift = 24; shift >= 0; shift -= 8)
        out += (char)(v >> shift);
}

void chunk(std::string &png, const char *type, const std::string &data)
{
    put32(png, (uint32_t)data.size());
    std::string body = type + data;
    uint32_t crc = 0xFFFFFFFF;
    for (unsigned char byte : body) {
        crc ^= byte;
        for (int i = 0; i < 8; i++)
            crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320 : 0);
    }
    png += body;
    put32(png, ~crc);
}

// rows: for each line a filter byte 0 and then 3 bytes a pixel. The deflate stream is of stored blocks: no compressor is needed.
bool save(const char *path, int width, int height, const std::string &rows)
{
    std::string header, z = "\x78\x01";
    put32(header, (uint32_t)width);
    put32(header, (uint32_t)height);
    header += std::string("\x08\x02\x00\x00\x00", 5);    // 8 bits, RGB
    size_t at = 0;
    do {
        size_t n = std::min<size_t>(rows.size() - at, 0xFFFF);
        z += (char)(at + n == rows.size());
        z += (char)n;
        z += (char)(n >> 8);
        z += (char)~n;
        z += (char)(~n >> 8);
        z.append(rows, at, n);
        at += n;
    } while (at < rows.size());
    uint32_t a = 1, b = 0;
    for (unsigned char byte : rows) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    put32(z, b << 16 | a);
    std::string png = "\x89PNG\r\n\x1a\n";
    chunk(png, "IHDR", header);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", "");
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
    return fclose(f) == 0 && ok;
}

void put_pixel(std::string &rows, uint16_t p)
{
    for (int shift = 0; shift < 15; shift += 5) {
        int c = p >> shift & 31;
        rows += (char)(c << 3 | c >> 2);
    }
}
}

bool SoftGpu::write_png(const char *path, const GpuDisplay &d) const
{
    if (d.w <= 0 || d.h <= 0)
        return false;
    std::string rows;
    if (scale > 1 && d.enabled && !d.rgb24) {
        for (int y = 0; y < d.h * scale; y++) {
            rows += '\0';
            for (int x = 0; x < d.w * scale; x++)
                put_pixel(rows, large[(size_t)((d.y * scale + y) & (512 * scale - 1)) * 1024 * scale + ((d.x * scale + x) & (1024 * scale - 1))]);
        }
        return save(path, d.w * scale, d.h * scale, rows);
    }
    for (int y = 0; y < d.h; y++) {
        rows += '\0';
        const uint16_t *line = vram + ((d.y + y) & 511) * 1024;
        for (int x = 0; x < d.w; x++) {
            if (!d.enabled)
                rows.append(3, '\0');
            else if (d.rgb24)
                for (int i = 0; i < 3; i++) {
                    int byte = d.x * 2 + x * 3 + i;
                    rows += (char)(line[byte / 2 & 1023] >> (byte % 2 * 8));
                }
            else
                put_pixel(rows, line[(d.x + x) & 1023]);
        }
    }
    return save(path, d.w, d.h, rows);
}

bool SoftGpu::write_vram_png(const char *path) const
{
    return write_png(path, GpuDisplay{0, 0, 1024, 512, false, true});
}
