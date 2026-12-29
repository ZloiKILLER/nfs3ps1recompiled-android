// Runs on the phone: the same GP0 commands through gpu.cpp into the GLES backend and into the software one, then VRAM of the two is compared.
//
//   gpu_compare [--scale N] [--seed N] [--step] [--dump prefix] [--whole] [--poor] [--window picture.ppm] [--time PICTURES] [--gles2] [--merge] [--full] [--soft] [--edges] [--television] [--again] [--extras LETTERS] [--queue] [--draw-hidden] [--deep] [file]
//
// Without a file: built-in groups of edge cases and random primitives, the window's picture and suspend/resume.
// A file is GP0 commands as 32-bit words. If it starts with "GPUR", then follow 96 bytes of gpu_save_state(), 1 MB of VRAM (1024x512
// 16-bit words) and the commands. "GPUY" is what the console run's "record" writes: with the exact points, which the backends then draw with.
//   --step   with a file: compare after every primitive and stop at the first one that differs (slow)
//   --whole  a file with exact points is drawn without them, as the PS1 does
//   --poor   as if there were no memory for more than scale 2 nor for the copy of the picture
//   --time   a file of GPUY with so many pictures is drawn over and over for five seconds, as fast as the chip can; nothing is compared
//   --gles2  the backend of OpenGL ES 2.0, which may differ in a few pixels of a thousand
//   --merge  what is opaque and what is not in the same draws, as the game has it: bit 15 is not looked at then
//   --full, --soft, --edges  full colour, smooth textures, smooth edges. With full colour one step more or less is let pass, and what is blended
//            or has smooth edges is drawn but not compared; the last two have checks of their own at scale 1
//   --television  the window shows the picture as an old television; that has a check of its own
//   --extras h haze, l soft shadows and lights, s sharp instruments, t smooth edges of textures with holes. The first, third and fourth have checks of
//            their own, the last two with --merge only; a file is drawn with them as a race is
//   --queue  the backend is told everything through gpu_queue.h and draws on a thread of its own; between the commands the context comes back
//   --draw-hidden  what is covered up is drawn as well, as the launcher's switch has it; without this and with --merge it is left out
//   --deep   a file with exact points is drawn by its true depth, as a race with them is; what differs from the console's order is meant to
//            With --soft and --merge the smooth textures are then taken from those that are made ready beforehand, which is not done without it
//   --again  a file with exact points is drawn as a race is above 30 pictures a second (redraw.h): once, once more where it is, which has to come
//            to the same but for a pixel or two, and then with the camera further on, turned and rolled
//   --window write the picture as a window of 1440x1080 shows it
//   --fps N  the window shows that number, see fps.h
//   --dump   write <prefix>_soft.bin and <prefix>_gl.bin, VRAM as raw 16-bit words
// Exit code: 0 agreement (exact where nothing is blended, one 5-bit step where it is, a few pixels in
// a thousand with exact points), 1 differences, 2 cannot run.
//
// Build, from the project's folder (one line):
//   aarch64-linux-android26-clang++ -std=c++17 -O2 -Wall -static-libstdc++ -Iruntime -Itools/headless tests/gpu_compare.cpp
//       runtime/gpu.cpp runtime/gpu_queue.cpp runtime/redraw.cpp runtime/gpu_gles.cpp runtime/gpu_gles2.cpp runtime/gte.cpp tools/headless/gpu_soft.cpp -lEGL -lGLESv3 -llog -o gpu_compare
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gpu_gles.h"
#include "gpu_queue.h"
#include "gpu_soft.h"
#include "port.h"
#include "psx.h"

// What gpu.cpp and the backend need of the rest of the program.
u8 g_memory[0x1000000];

void psx_fatal(const Ctx *, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    exit(2);
}

void port_log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stdout, format, args);
    va_end(args);
    fputc('\n', stdout);
}

namespace {

constexpr int W = 1024, H = 512, WINDOW_W = 640, WINDOW_H = 480;
int surface_w = WINDOW_W, surface_h = WINDOW_H;

// Both backends at once.
struct Tee : GpuBackend {
    GpuBackend *gl = nullptr;
    SoftGpu *soft = nullptr;
    long primitives = 0;

    void triangle(const GpuStyle &s, const GpuVertex v[3]) override { primitives++, soft->triangle(s, v), gl->triangle(s, v); }
    void quad(const GpuStyle &s, const GpuVertex v[4]) override { primitives += 2, soft->quad(s, v), gl->quad(s, v); }
    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override { primitives++, soft->rect(s, c, w, h), gl->rect(s, c, w, h); }
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override { primitives++, soft->line(s, a, b), gl->line(s, a, b); }
    void fill(int x, int y, int w, int h, uint16_t c) override { primitives++, soft->fill(x, y, w, h, c), gl->fill(x, y, w, h, c); }
    void upload(int x, int y, int w, int h, const uint16_t *p) override
    {
        primitives++, soft->upload(x, y, w, h, p), gl->upload(x, y, w, h, p);
    }
    void copy(int fx, int fy, int x, int y, int w, int h) override
    {
        primitives++, soft->copy(fx, fy, x, y, w, h), gl->copy(fx, fy, x, y, w, h);
    }
    // what gpu.cpp reads to apply the mask is the reference's: both get the same upload after it
    void read(int x, int y, int w, int h, uint16_t *p) override { soft->read(x, y, w, h, p); }
    void present(const GpuDisplay &d) override { soft->present(d), gl->present(d); }
    void squeeze(float width, float still) override { gl->squeeze(width, still); }
    void race() override { gl->race(); }
};

Tee tee;
SoftGpu soft;

// ---- the context -------------------------------------------------------------------
EGLDisplay display;
EGLConfig config;
EGLSurface surface;
EGLContext context;

bool gles2 = false, merged = false;
enum { AS_PS1, A_STEP, NOT_COMPARED } slack = AS_PS1;       // what check() lets pass when the picture is to be better than the PS1's
int context_version = 3;
long drawn_wrong = 0;       // with --gles2: pixels of all the groups that were let pass

bool make_context()
{
    const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, context_version, EGL_NONE};
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
    return context != EGL_NO_CONTEXT && eglMakeCurrent(display, surface, surface, context);
}

GpuQueue *queue = nullptr;  // with --queue
long handed = 0;

// Commands for the backend that is at work, on its thread if it has one.
void draw(const uint32_t *words, int count, const Exact *exact = nullptr)
{
    if (!queue)
        return gpu_gp0(words, count, exact);
    const auto let_go = [] { eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); };
    let_go();
    const bool given = queue->start({[] { return bool(eglMakeCurrent(display, surface, surface, context)); }, [](const GpuQueue::Picture &) {}, let_go});
    handed += given;
    if (given)
        gpu_gp0(words, count, exact);
    queue->stop();
    if (!given || !eglMakeCurrent(display, surface, surface, context))
        printf("the context does not go from thread to thread\n"), exit(2);
}

bool open_egl()
{
    display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr))
        return false;
    const EGLint wanted[] = {EGL_RENDERABLE_TYPE, context_version == 2 ? EGL_OPENGL_ES2_BIT : 0x40 /* ES 3 */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLint count = 0;
    if (!eglChooseConfig(display, wanted, &config, 1, &count) || count < 1)
        return false;
    const EGLint size[] = {EGL_WIDTH, surface_w, EGL_HEIGHT, surface_h, EGL_NONE};
    surface = eglCreatePbufferSurface(display, config, size);
    return surface != EGL_NO_SURFACE && make_context();
}

// ---- comparing ---------------------------------------------------------------------
std::vector<uint16_t> gl_vram(size_t(W) * H);

struct Difference {
    long pixels = 0, far = 0, mask = 0;     // differing; by more than one step in a channel; in bit 15
    int most[3] = {};
    int x = -1, y = -1;
    uint16_t soft_at = 0, gl_at = 0;
    void add(int px, int py, uint16_t a, uint16_t b)
    {
        if (a == b)
            return;
        if (!pixels)
            x = px, y = py, soft_at = a, gl_at = b;
        pixels++;
        bool is_far = false;
        for (int c = 0; c < 3; c++) {
            int d = std::abs((a >> (5 * c) & 31) - (b >> (5 * c) & 31));
            most[c] = std::max(most[c], d);
            is_far = is_far || d > 1;
        }
        far += is_far;
        mask += ((a ^ b) & 0x8000) != 0;
    }
    void print(const char *what) const
    {
        printf("  %s: %ld pixels differ, %ld by more than a step, %ld in bit 15; most r %d g %d b %d; first at %d,%d soft %04X gl %04X\n",
               what, pixels, far, mask, most[0], most[1], most[2], x, y, soft_at, gl_at);
    }
};

Difference difference(int x0, int y0, int w, int h)
{
    Difference d;
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            d.add(x, y, soft.vram[y * W + x], gl_vram[y * W + x]);
    return d;
}

void read_gl() { tee.gl->read(0, 0, W, H, gl_vram.data()); }

// Compares the whole of VRAM, says where it differs by areas of 256x256 and then makes the GL side equal again.
bool check(const char *name, bool exact)
{
    read_gl();
    Difference all = difference(0, 0, W, H);
    if (merged)
        all.mask = 0;
    constexpr long FEW = 512 * 480 * 3 / 1000;
    const bool same = exact && !merged ? all.pixels == 0 : all.far == 0 && all.mask == 0;
    // Steep random textures: a texel's edge comes to a pixel at every other one, and there GLES 2 may take the neighbour.
    const bool steep = strstr(name, "textured polygons") || strstr(name, ", textured") || strstr(name, "random");
    const bool ok_here = gles2 ? all.far + all.mask <= (steep ? FEW * 5 : FEW) : same;
    if (gles2 && !same && slack != NOT_COMPARED)
        drawn_wrong += all.far + all.mask;
    bool ok = ok_here || slack == NOT_COMPARED || (slack == A_STEP && !gles2 && !all.far && !all.mask);
    printf("%-44s %s", name, slack == NOT_COMPARED ? "not compared" : ok ? "ok" : "FAILED");
    if (slack == NOT_COMPARED)
        printf(" (%ld pixels differ)\n", all.pixels);
    else if (all.pixels)
        printf(" (%ld pixels differ)", all.pixels);
    if (slack != NOT_COMPARED)
        printf("\n");
    if (all.pixels) {
        for (int y = 0; y < H && slack != NOT_COMPARED; y += 256)
            for (int x = 0; x < W; x += 256) {
                Difference d = difference(x, y, 256, 256);
                if (d.pixels) {
                    char where[64];
                    snprintf(where, sizeof where, "area %d,%d 256x256", x, y);
                    d.print(where);
                }
            }
        tee.gl->upload(0, 0, W, H, soft.vram);
    }
    GLenum e = glGetError();
    if (e != GL_NO_ERROR) {
        printf("  GL error %04X\n", e);
        ok = false;
    }
    return ok;
}

bool gl_ok_here()
{
    const GLenum e = glGetError();
    if (e != GL_NO_ERROR)
        printf("  GL error %04X\n", e);
    return e == GL_NO_ERROR;
}

// ---- making commands ---------------------------------------------------------------
uint32_t rng_state = 1;
int rnd(int n)          // 0..n-1
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return int(rng_state % uint32_t(n));
}
int between(int a, int b) { return a + rnd(b - a + 1); }

std::vector<uint32_t> list;
void put(std::initializer_list<uint32_t> words) { list.insert(list.end(), words); }
void send()
{
    draw(list.data(), int(list.size()));
    list.clear();
}

uint32_t xy(int x, int y) { return uint32_t(x & 0xFFFF) | uint32_t(y) << 16; }
uint32_t colour() { return rnd(4) == 0 ? (rnd(2) ? 0xFFFFFF : 0x808080) : uint32_t(rnd(1 << 24)); }

struct Texture {
    int depth, page_x, page_y, clut_x, clut_y;
    uint32_t page(int blend) const { return uint32_t(page_x / 64) | uint32_t(page_y / 256) << 4 | uint32_t(blend) << 5 | uint32_t(depth) << 7; }
    uint32_t clut() const { return uint32_t(clut_x / 16) | uint32_t(clut_y) << 6; }
};
const Texture textures[4] = {{0, 512, 0, 512, 480}, {1, 640, 0, 512, 481}, {2, 768, 0, 0, 0}, {0, 512, 256, 640, 490}};

void environment(uint32_t page_bits, bool dither)
{
    put({0xE1000000 | page_bits | uint32_t(dither) << 9, 0xE2000000});
}
void area(int x0, int y0, int x1, int y1)
{
    put({0xE3000000 | uint32_t(x0) | uint32_t(y0) << 10, 0xE4000000 | uint32_t(x1) | uint32_t(y1) << 10});
}
void offset(int x, int y) { put({0xE5000000 | uint32_t(x & 0x7FF) | uint32_t(y & 0x7FF) << 11}); }
void mask_bits(bool set, bool test) { put({0xE6000000 | uint32_t(set) | uint32_t(test) << 1}); }
void window(int mx, int my, int ox, int oy) { put({0xE2000000 | uint32_t(mx | my << 5 | ox << 10 | oy << 15)}); }

struct Kind {
    bool textured = false, gouraud = false, quad = false, semi = false, raw = false;
};

// A polygon with vertices around (cx, cy), `size` across.
void polygon(const Kind &k, const Texture &t, int blend, int cx, int cy, int size)
{
    int count = k.quad ? 4 : 3;
    uint32_t op = 0x20 | (k.gouraud ? 0x10 : 0) | (k.quad ? 8 : 0) | (k.textured ? 4 : 0) | (k.semi ? 2 : 0) | (k.raw ? 1 : 0);
    for (int i = 0; i < count; i++) {
        if (i == 0)
            put({op << 24 | colour()});
        else if (k.gouraud)
            put({colour()});
        put({xy(cx + between(-size, size), cy + between(-size, size))});
        if (k.textured) {
            uint32_t uv = uint32_t(rnd(256)) | uint32_t(rnd(256)) << 8;
            if (i == 0)
                uv |= t.clut() << 16;
            if (i == 1)
                uv |= t.page(blend) << 16;
            put({uv});
        }
    }
}

void rectangle(bool textured, bool semi, bool raw, const Texture &t, int x, int y, int w, int h)
{
    uint32_t op = 0x60 | (textured ? 4 : 0) | (semi ? 2 : 0) | (raw ? 1 : 0);
    put({op << 24 | colour(), xy(x, y)});
    if (textured)
        put({uint32_t(rnd(256)) | uint32_t(rnd(256)) << 8 | t.clut() << 16});
    put({xy(w, h)});
}

void line(bool gouraud, bool semi, int points, int cx, int cy, int size)
{
    uint32_t op = 0x40 | (gouraud ? 0x10 : 0) | (points > 2 ? 8 : 0) | (semi ? 2 : 0);
    for (int i = 0; i < points; i++) {
        if (i == 0)
            put({op << 24 | colour()});
        else if (gouraud)
            put({colour()});
        put({xy(cx + between(-size, size), cy + between(-size, size))});
    }
    if (points > 2)
        put({0x55555555});
}

// Random words for a texture: every fifth texel transparent, a half of them semi-transparent.
void upload_random(int x, int y, int w, int h)
{
    put({0xA0000000, xy(x, y), xy(w, h)});
    uint32_t pair = 0;
    for (int i = 0; i < w * h; i++) {
        uint32_t p = rnd(5) == 0 ? 0u : uint32_t(rnd(0x10000));
        if (i & 1)
            put({pair | p << 16});
        else
            pair = p;
    }
    if (w * h & 1)
        put({pair});
}

// The state every group starts from: cleared draw area, textures, nothing set.
void prepare()
{
    mask_bits(false, false);
    offset(0, 0);
    area(0, 0, 511, 479);
    environment(0, false);
    put({0x02000000 | 0x203040, xy(0, 0), xy(512, 480)});
    send();
}

// ---- the groups ------------------------------------------------------------------
void g_edges()
{
    // triangles sharing edges, slivers, one pixel wide, horizontal and vertical edges, all drawn with B+F: a pixel drawn twice shows
    environment(1u << 5, false);
    int px[9][9], py[9][9];
    for (int j = 0; j < 9; j++)
        for (int i = 0; i < 9; i++) {
            px[j][i] = 10 + i * 17 + (i % 8 ? between(-6, 6) : 0);
            py[j][i] = 10 + j * 17 + (j % 8 ? between(-6, 6) : 0);
        }
    for (int j = 0; j < 8; j++)
        for (int i = 0; i < 8; i++)
            put({0x2A000000 | 0x303030, xy(px[j][i], py[j][i]), xy(px[j][i + 1], py[j][i + 1]), xy(px[j + 1][i], py[j + 1][i]),
                 xy(px[j + 1][i + 1], py[j + 1][i + 1])});
    for (int i = 0; i < 40; i++)        // fans around one point
        put({0x22000000 | 0x202020, xy(300, 100), xy(300 + between(-90, 90), 100 + between(-90, 90)),
             xy(300 + between(-90, 90), 100 + between(-90, 90))});
    for (int i = 0; i < 64; i++) {      // slivers and needles
        int x = 16 + (i % 8) * 60, y = 180 + (i / 8) * 36;
        put({0x22000000 | 0x404040, xy(x, y), xy(x + between(0, 50), y + between(0, 1)), xy(x + between(0, 50), y + between(0, 32))});
    }
    put({0x22000000 | 0x101010, xy(-500, -200), xy(520, -200), xy(10, 300)});       // far outside
    put({0x22000000 | 0x101010, xy(0, 0), xy(1023, 0), xy(0, 511)});                // the largest there is
    put({0x22000000 | 0x101010, xy(0, 0), xy(1024, 0), xy(0, 100)});                // too large: nothing
}

void g_flat_and_gouraud(bool dither)
{
    environment(0, dither);
    for (int i = 0; i < 300; i++) {
        Kind k;
        k.gouraud = i % 2;
        k.quad = rnd(2);
        polygon(k, textures[0], 0, between(0, 511), between(0, 479), rnd(10) ? between(2, 40) : 250);
    }
}

void g_textured(bool dither)
{
    for (int i = 0; i < 300; i++) {
        const Texture &t = textures[rnd(4)];
        environment(t.page(0), dither);
        if (rnd(5) == 0)
            window(rnd(32), rnd(32), rnd(32), rnd(32));
        Kind k;
        k.textured = true;
        k.gouraud = rnd(2);
        k.quad = rnd(2);
        k.raw = rnd(4) == 0;
        polygon(k, t, 0, between(0, 511), between(0, 479), rnd(10) ? between(2, 50) : 200);
    }
    window(0, 0, 0, 0);
}

void g_rectangles()
{
    for (int i = 0; i < 200; i++) {
        const Texture &t = textures[rnd(4)];
        environment(t.page(0), true);
        if (rnd(5) == 0)
            window(rnd(32), rnd(32), rnd(32), rnd(32));
        bool textured = rnd(3) != 0;
        rectangle(textured, false, textured && rnd(3) == 0, t, between(-20, 500), between(-20, 470), rnd(10) ? between(1, 48) : 300,
                  between(1, 48));
    }
    window(0, 0, 0, 0);
}

void g_lines(bool semi)
{
    for (int i = 0; i < 300; i++) {
        environment(uint32_t(rnd(4)) << 5, rnd(2));
        line(rnd(2), semi, rnd(5) ? 2 : between(3, 6), between(0, 511), between(0, 479), rnd(8) ? 40 : 400);
    }
    for (int d = -8; d <= 8; d++)       // every small slope, both ways round
        for (int e = -8; e <= 8; e++)
            put({0x40FFFFFF, xy(20 + (d + 8) * 20, 20 + (e + 8) * 20), xy(20 + (d + 8) * 20 + d, 20 + (e + 8) * 20 + e)});
}

void g_blend(bool textured)
{
    for (int mode = 0; mode < 4; mode++)
        for (int i = 0; i < 60; i++) {
            const Texture &t = textures[rnd(4)];
            environment(t.page(mode), rnd(2));
            int cx = 64 + mode * 128 + between(-40, 40), cy = between(30, 450);
            if (rnd(3) == 0) {
                rectangle(textured, true, textured && rnd(3) == 0, t, cx - 20, cy - 20, between(1, 60), between(1, 60));
            } else {
                Kind k;
                k.textured = textured;
                k.semi = true;
                k.gouraud = rnd(2);
                k.quad = rnd(2);
                k.raw = textured && rnd(3) == 0;
                polygon(k, t, mode, cx, cy, between(4, 60));
            }
        }
}

void g_stacks()         // many layers of one mode on one place: where the rounding of blending would add up
{
    for (int mode = 0; mode < 4; mode++) {
        environment(uint32_t(mode) << 5, false);
        for (int i = 0; i < 24; i++)
            put({0x62000000 | uint32_t(i * 0x050301 + 0x081018), xy(mode * 100 + i, 10 + i), xy(64, 64)});
        const Texture &t = textures[2];
        environment(t.page(mode), false);
        for (int i = 0; i < 24; i++)
            rectangle(true, true, false, t, mode * 100 + i, 120 + i, 64, 64);
    }
}

void g_mask()
{
    for (int i = 0; i < 250; i++) {
        mask_bits(rnd(2), rnd(2));
        const Texture &t = textures[rnd(4)];
        int mode = rnd(4);
        environment(t.page(mode), false);
        int cx = between(20, 240), cy = between(20, 200);
        if (rnd(4) == 0) {
            line(false, rnd(2), 2, cx, cy, 30);
        } else {
            Kind k;
            k.textured = rnd(2);
            k.semi = rnd(2);
            k.quad = rnd(2);
            polygon(k, t, mode, cx, cy, between(4, 50));
        }
    }
    mask_bits(false, false);
}

void g_clip_and_offset()
{
    for (int i = 0; i < 200; i++) {
        int x = rnd(480), y = rnd(440);
        area(x, y, x + between(0, 30), y + between(0, 30));
        if (rnd(10) == 0)
            area(x + 1, y, x, y);       // empty
        offset(x + between(-10, 10), y + between(-10, 10));
        environment(textures[2].page(0), true);
        Kind k;
        k.textured = rnd(2);
        k.gouraud = rnd(2);
        polygon(k, textures[2], 0, 10, 10, 60);
    }
    offset(0, 0);
    area(0, 0, 511, 479);
}

void g_areas()
{
    upload_random(1000, 500, 60, 30);       // over both edges
    put({0x02000000 | 0x88F840, xy(1008, 490), xy(48, 40)});
    put({0x80000000, xy(990, 495), xy(20, 20), xy(70, 40)});
    put({0x80000000, xy(20, 20), xy(1000, 505), xy(70, 40)});
    for (int i = 0; i < 40; i++) {          // copies that overlap themselves, in all directions
        int x = between(60, 400), y = between(60, 400);
        upload_random(x, y, 17, 9);
        put({0x80000000, xy(x, y), xy(x + between(-12, 12), y + between(-6, 6)), xy(17, 9)});
    }
    for (int i = 0; i < 20; i++)
        put({0x02000000 | colour(), xy(rnd(1024), rnd(480)), xy(between(1, 100), between(1, 100))});
    put({0x02000000 | 0x203040, xy(512, 256), xy(16, 16)});
    mask_bits(true, true);                  // upload and copy under the mask
    upload_random(100, 100, 33, 21);
    put({0x80000000, xy(100, 100), xy(110, 105), xy(33, 21)});
    mask_bits(false, false);
}

// What was drawn is looked at as a texture and as a CLUT, and drawn into again after it was one. No primitive draws into what it looks
// at itself: the software backend would see its own pixels, the GLES one sees what was there before it, and the hardware's texture cache
// makes it a matter of chance there.
void g_render_to_texture()
{
    for (int i = 0; i < 60; i++) {
        environment(0, true);
        Kind k;
        k.gouraud = true;
        polygon(k, textures[0], 0, 64 + rnd(128), 320 + rnd(100), 60);      // into what was a source
        send();
        Texture drawn = {rnd(3), 0, 256, 16 * rnd(8), 300 + rnd(100)};      // inside the draw area
        environment(drawn.page(0), false);
        Kind t;
        t.textured = true;
        t.quad = true;
        t.raw = rnd(2);
        t.semi = rnd(3) == 0;
        polygon(t, drawn, rnd(4), 330 + rnd(120), 100 + rnd(300), 50);
        rectangle(true, false, true, drawn, between(300, 450), between(0, 60), 32, 32);
    }
    put({0x80000000, xy(0, 256), xy(600, 300), xy(128, 128)});      // drawn pixels out to the texture area
    Texture copied = {2, 576, 256, 0, 0};
    environment(copied.page(0), false);
    rectangle(true, false, true, copied, 0, 0, 160, 160);
}

void g_random(int count)
{
    for (int i = 0; i < count; i++) {
        const Texture &t = textures[rnd(4)];
        int mode = rnd(4);
        environment(t.page(mode), rnd(2));
        int what = rnd(20), cx = between(0, 511), cy = between(0, 479);
        if (what == 0)
            line(rnd(2), rnd(2), 2, cx, cy, 80);
        else if (what < 5)
            rectangle(rnd(2), rnd(4) == 0, rnd(2), t, cx, cy, between(1, 64), between(1, 64));
        else {
            Kind k;
            k.textured = rnd(3) != 0;
            k.gouraud = rnd(2);
            k.quad = rnd(2);
            k.semi = rnd(6) == 0;
            k.raw = k.textured && rnd(5) == 0;
            polygon(k, t, mode, cx, cy, rnd(10) ? between(2, 40) : 150);
        }
    }
}

// A mesh of exact points in perspective, semi-transparent and added up: a gap between two triangles or a pixel drawn by both would show.
// Its border is on whole pixels, so that the pixels in it are the same at every scale.
void g_exact_mesh()
{
    constexpr int N = 12, STEP = 24;
    environment(1 << 5, false);
    send();
    Exact at[N + 1][N + 1];
    for (int j = 0; j <= N; j++)
        for (int i = 0; i <= N; i++) {
            float x = float(100 + STEP * i), y = float(80 + STEP * j);
            if (i && i < N)
                x += float(rnd(1000)) / 1000 * (STEP / 2 - 1);      // less than half a step, or triangles would fold over
            if (j && j < N)
                y += float(rnd(1000)) / 1000 * (STEP / 2 - 1);
            at[j][i] = {x, y, float(between(100, 4000))};
        }
    gpu_exact(true);
    for (int j = 0; j < N; j++)
        for (int i = 0; i < N; i++) {
            const Exact q[4] = {at[j][i], at[j][i + 1], at[j + 1][i], at[j + 1][i + 1]};
            uint32_t words[5] = {0x2A402010};
            Exact exact[5] = {};
            for (int k = 0; k < 4; k++)
                words[k + 1] = xy(int(q[k].x), int(q[k].y)), exact[k + 1] = q[k];
            draw(words, 5, exact);
        }
    gpu_exact(false);
}

// ---- the window ------------------------------------------------------------------
// The picture in a 640x480 window: 320x240 is twice the size, so every window pixel is one of VRAM, 15-bit and 24-bit.
bool window_test(int scale)
{
    bool ok = true;
    for (int rgb24 = 0; rgb24 < 2; rgb24++) {
        GpuDisplay d = {0, 0, 320, 240, rgb24 != 0, true};
        std::vector<uint16_t> pixels(size_t(480) * 240);
        for (uint16_t &p : pixels)
            p = uint16_t(rnd(0x10000));
        tee.upload(0, 0, rgb24 ? 480 : 320, 240, pixels.data());
        tee.present(d);
        std::vector<uint8_t> shown(size_t(WINDOW_W) * WINDOW_H * 4);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glReadPixels(0, 0, WINDOW_W, WINDOW_H, GL_RGBA, GL_UNSIGNED_BYTE, shown.data());
        // With smooth textures a movie is enlarged by Catmull and Rom's curves: at twice the size a pixel lies a quarter to either side of a texel.
        const bool curves = rgb24 && gpu_gles_is.soft_textures;
        const auto smooth = [&](int x, int y, int c) {
            static const float SHARE[4] = {-0.0703125f, 0.8671875f, 0.2265625f, -0.0234375f};
            float sum = 0;
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) {
                    const int u = std::clamp(x / 2 + (x % 2 ? i - 1 : 1 - i), 0, 319), v = std::clamp(y / 2 + (y % 2 ? j - 1 : 1 - j), 0, 239), byte = u * 3 + c;
                    sum += SHARE[i] * SHARE[j] * float(soft.vram[v * W + byte / 2] >> (byte % 2 * 8) & 255);
                }
            return int(std::clamp(sum, 0.0f, 255.0f) + 0.5f);
        };
        long wrong = 0;
        for (int y = 0; y < WINDOW_H; y++)
            for (int x = 0; x < WINDOW_W; x++) {
                const uint8_t *got = &shown[(size_t(WINDOW_H - 1 - y) * WINDOW_W + x) * 4];
                for (int c = 0; c < 3; c++) {
                    int want;
                    if (curves) {
                        want = smooth(x, y, c);
                    } else if (rgb24) {
                        int byte = (x / 2) * 3 + c;
                        want = soft.vram[(y / 2) * W + byte / 2] >> (byte % 2 * 8) & 255;
                    } else {
                        want = ((soft.vram[(y / 2) * W + x / 2] >> (5 * c) & 31) * 255 + 15) / 31;
                    }
                    // at higher scales the window is not a whole multiple of the picture: only whole multiples are exact
                    if (std::abs(got[c] - want) > (curves ? 4 : 1)) {       // a chip's own filter knows 256 places between two texels
                        wrong++;
                        break;
                    }
                }
            }
        bool must = rgb24 || scale <= 2;
        printf("window, %-36s %s (%ld pixels wrong)\n", rgb24 ? "24-bit" : "15-bit", !wrong ? "ok" : must ? "FAILED" : "differs, not counted",
               wrong);
        ok = ok && (!wrong || !must);
    }
    return ok;
}

// Black, grey and white side by side: the grey has dark lines and is as bright as without them, white stays white, and at the edge between black
// and grey red comes first and blue last.
bool television;
bool television_test()
{
    std::vector<uint16_t> pixels(size_t(320) * 240);
    for (size_t i = 0; i < pixels.size(); i++)
        pixels[i] = i % 320 < 100 ? 0 : i % 320 < 200 ? 0x4210 : 0x7FFF;
    tee.upload(0, 0, 320, 240, pixels.data());
    tee.present({0, 0, 320, 240, false, true});
    std::vector<uint8_t> shown(size_t(WINDOW_W) * WINDOW_H * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, WINDOW_W, WINDOW_H, GL_RGBA, GL_UNSIGNED_BYTE, shown.data());
    auto at = [&](int x, int y) { return &shown[(size_t(WINDOW_H - 1 - y) * WINDOW_W + x) * 4]; };
    double mean = 0, deep = 0;
    int first[3] = {0, 0, 0}, white = 255;
    for (int y = 0; y < WINDOW_H; y++)
        for (int x = 0; x < WINDOW_W; x++) {
            const uint8_t *p = at(x, y);
            if (x >= 220 && x < 380)
                mean += p[1], deep += y % 2 ? -p[1] : p[1];
            if (x >= 420)
                white = std::min({white, int(p[0]), int(p[1]), int(p[2])});
        }
    mean /= 160.0 * WINDOW_H, deep /= 160.0 * WINDOW_H;
    for (int c = 0; c < 3; c++)
        while (first[c] < WINDOW_W - 1 && at(first[c], 200)[c] < 50)
            first[c]++;
    const bool ok = std::abs(mean - 132) < 3 && deep > 28 && deep < 42 && white >= 253 && first[0] < first[1] && first[1] < first[2] && gl_ok_here();
    printf("%-44s %s (grey %.1f, lines %.1f, white %d, the edge at %d %d %d)\n", "as an old television", ok ? "ok" : "FAILED", mean, deep, white, first[0], first[1], first[2]);
    return ok;
}

// Flat pictures drawn as polygons, a texel for each pixel, forwards and mirrored: at any scale all of the picture has to be the PS1's own
// pixels made larger. Stretched ones: their last pixel, which must not show the texel after the last. Looked at in a part of the window
// where a pixel is one of the picture.
bool flat_pictures_test(int scale, bool stretched)
{
    constexpr int SHOWN_W = 480, SHOWN_H = 360;         // whole multiples of every scale
    const int w = SHOWN_W / scale, h = SHOWN_H / scale;
    std::vector<bool> looked_at(size_t(w) * h, !stretched);
    prepare();
    for (int i = 0; i < (stretched ? (w / 16) * (h / 12) : 400); i++) {
        const Texture &t = textures[rnd(4)];
        environment(t.page(0), rnd(2));
        int dx = between(1, 40), dy = between(1, 40), x = between(-10, w), y = between(-10, h), du = dx, dv = dy;
        if (stretched) {                // side by side
            dx = between(1, 16), dy = between(1, 12), x = i % (w / 16) * 16, y = i / (w / 16) * 12, du = between(1, 60), dv = between(1, 60);
            looked_at[size_t(y + dy - 1) * w + x + dx - 1] = true;
        }
        int u0 = rnd(256 - du), u1 = u0 + du, v0 = rnd(256 - dv), v1 = v0 + dv;
        if (rnd(2))
            std::swap(u0, u1);
        if (rnd(2))
            std::swap(v0, v1);
        auto uv = [](int u, int v) { return uint32_t(u | v << 8); };
        put({(rnd(2) ? 0x2C000000 : 0x2D000000) | colour(), xy(x, y), uv(u0, v0) | t.clut() << 16, xy(x + dx, y), uv(u1, v0) | t.page(0) << 16,
             xy(x, y + dy), uv(u0, v1), xy(x + dx, y + dy), uv(u1, v1)});
    }
    send();
    gpu_gles_window(SHOWN_W, SHOWN_H);
    tee.present({0, 0, w, h, false, true});
    std::vector<uint8_t> shown(size_t(SHOWN_W) * SHOWN_H * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, SHOWN_W, SHOWN_H, GL_RGBA, GL_UNSIGNED_BYTE, shown.data());
    gpu_gles_window(WINDOW_W, WINDOW_H);
    long wrong = 0;
    for (int y = 0; y < SHOWN_H; y++)
        for (int x = 0; x < SHOWN_W; x++)
            for (int c = 0; c < 3 && looked_at[size_t(y / scale) * w + x / scale]; c++) {
                int want = ((soft.vram[(y / scale) * W + x / scale] >> (5 * c) & 31) * 255 + 15) / 31;
                if (std::abs(shown[(size_t(SHOWN_H - 1 - y) * SHOWN_W + x) * 4 + c] - want) > 1) {
                    wrong++;
                    break;
                }
            }
    printf("%-44s %s (%ld pixels wrong)\n", stretched ? "flat pictures, stretched, the last pixel" : "flat pictures, larger", wrong ? "FAILED" : "ok", wrong);
    return !wrong;
}

// Drawn with squeeze(): plain things whose edges are on whole pixels then, too, against the same drawn narrow. And a texture, of which every
// second column is left, at scale 1, where a pixel is one of VRAM.
bool squeeze_test(int scale)
{
    bool ok = true;
    for (int still : {0, 320, 160}) {
        prepare();
        const auto to = [&](int x) { return still + (x - still) / 2; };
        struct Flat { int x, y, w, h; uint32_t colour; bool rect; };
        std::vector<Flat> all;
        for (int i = 0; i < 300; i++)
            all.push_back({2 * between(0, 150), between(0, 230), 2 * between(1, 20), between(1, 40), colour(), rnd(2) != 0});
        for (int narrow = 0; narrow < 2; narrow++) {
            const auto x = [&](int at) { return narrow ? to(at) : at; };
            gpu_init(narrow ? (GpuBackend *)&soft : tee.gl);
            environment(0, false);
            area(x(40), 10, x(300) - 1, 200);
            send();
            if (!narrow)
                tee.gl->squeeze(0.5f, (float)still);
            for (const Flat &f : all) {
                const int x0 = x(f.x), x1 = x(f.x + f.w);
                if (f.rect)
                    put({0x60000000 | f.colour, xy(x0, f.y), xy(x1 - x0, f.h)});
                else
                    put({0x28000000 | f.colour, xy(x0, f.y), xy(x1, f.y), xy(x0, f.y + f.h), xy(x1, f.y + f.h)});
            }
            send();
            tee.gl->squeeze(1, 0);
        }
        gpu_init(&tee);
        ok &= check("squeezed, plain", true);
    }
    if (scale > 1)
        return ok;
    prepare();
    const Texture &t = textures[1];
    gpu_init(tee.gl);
    environment(t.page(0), false);
    area(0, 0, 511, 479);
    send();
    tee.gl->squeeze(0.5f, 0);
    put({0x65808080, xy(0, 0), t.clut() << 16, xy(200, 100)});
    send();
    tee.gl->squeeze(1, 0);
    gpu_init(&soft);
    environment(t.page(0), false);
    area(0, 0, 511, 479);
    for (int x = 0; x < 100; x++)
        put({0x65808080, xy(x, 0), uint32_t(2 * x + 1) | t.clut() << 16, xy(1, 100)});
    send();
    gpu_init(&tee);
    return check("squeezed, a texture", true) && ok;
}

// An upright picture with exact points, larger than its texels, against the four texels around each pixel reckoned here. Some with a texture
// window, some over its edge.
bool soft_textures_test()
{
    prepare();
    send();
    long wrong = 0, drawn = 0;
    for (int n = 0; n < 60; n++) {
        const Texture &t = textures[n % 4];
        environment(t.page(0), false);
        const int m = n % 3 ? 0 : 32 - (1 << rnd(4)), ox = rnd(32), oy = rnd(32);
        window(m, m, ox, oy);
        put({0x60000000, xy(0, 0), xy(512, 480)});
        send();
        const int u0 = rnd(200), v0 = rnd(200), u1 = u0 + between(4, 55), v1 = v0 + between(4, 55);
        const float x0 = 10.3f, y0 = 7.6f, x1 = x0 + float(between(200, 400)), y1 = y0 + float(between(200, 400));
        const Exact q[4] = {{x0, y0, 1000}, {x1, y0, 1000}, {x0, y1, 1000}, {x1, y1, 1000}};
        const uint32_t uv[4] = {uint32_t(u0 | v0 << 8) | t.clut() << 16, uint32_t(u1 | v0 << 8) | t.page(0) << 16, uint32_t(u0 | v1 << 8), uint32_t(u1 | v1 << 8)};
        uint32_t words[9] = {0x2C808080};
        Exact exact[9] = {};
        for (int k = 0; k < 4; k++)
            words[2 * k + 1] = xy(int(q[k].x), int(q[k].y)), exact[2 * k + 1] = q[k], words[2 * k + 2] = uv[k];
        gpu_exact(true);
        draw(words, 9, exact);
        gpu_exact(false);
        read_gl();
        auto texel = [&](int u, int v) {
            u = std::min(std::max(u, u0), u1), v = std::min(std::max(v, v0), v1);
            u = (u & ~(m * 8)) | (ox & m) * 8, v = (v & ~(m * 8)) | (oy & m) * 8;
            auto word = [&](int x, int y) { return soft.vram[(y & 511) * W + (x & 1023)]; };
            if (t.depth == 2)
                return word(t.page_x + u, t.page_y + v);
            const int bits = t.depth ? 8 : 4, each = 16 / bits, index = word(t.page_x + u / each, t.page_y + v) >> (u % each * bits) & ((1 << bits) - 1);
            return word(t.clut_x + index, t.clut_y);
        };
        for (int y = int(y0) + 2; y < int(y1) - 2; y++)
            for (int x = int(x0) + 2; x < int(x1) - 2; x++) {
                const float u = float(u0) + (float(x) + 0.5f - x0) / (x1 - x0) * float(u1 - u0), v = float(v0) + (float(y) + 0.5f - y0) / (y1 - y0) * float(v1 - v0);
                const int i = int(u), j = int(v);
                const float fu = u - float(i), fv = v - float(j);
                float sum[3] = {}, all = 0;
                for (int k = 0; k < 4; k++) {
                    const uint16_t w = texel(i + k % 2, j + k / 2);
                    const float share = (k % 2 ? fu : 1 - fu) * (k / 2 ? fv : 1 - fv);
                    if (w)
                        all += share;
                    for (int c = 0; c < 3; c++)
                        sum[c] += float(w >> (5 * c) & 31) * share;
                }
                if (std::abs(all - 0.5f) < 0.02f)
                    continue;           // either way
                drawn++;
                const uint16_t got = gl_vram[size_t(y) * W + x];
                for (int c = 0; c < 3; c++)
                    if (std::abs(float(got >> (5 * c) & 31) - (all > 0.5f ? sum[c] / all : 0)) > 1.1f) {
                        wrong++;
                        break;
                    }
            }
    }
    window(0, 0, 0, 0);
    send();
    tee.gl->upload(0, 0, W, H, soft.vram);
    const bool ok = wrong * 1000 <= drawn && gl_ok_here();
    printf("%-44s %s (%ld pixels wrong of %ld)\n", "smooth textures", ok ? "ok" : "FAILED", wrong, drawn);
    return ok;
}

// A slanting triangle: pixels on its edges have a part of it, and all together have its area. A mesh: no line where two triangles meet.
bool soft_edges_test()
{
    prepare();
    environment(1 << 5, false);
    put({0x60000000, xy(0, 0), xy(512, 480)});
    send();
    const Exact p[3] = {{20.2f, 30.4f, 500}, {460.7f, 90.1f, 500}, {130.3f, 440.8f, 500}};
    uint32_t words[4] = {0x20FFFFFF};
    Exact exact[4] = {};
    for (int k = 0; k < 3; k++)
        words[k + 1] = xy(int(p[k].x), int(p[k].y)), exact[k + 1] = p[k];
    gpu_exact(true);
    draw(words, 4, exact);
    gpu_exact(false);
    read_gl();
    long between_two = 0;
    double sum = 0;
    for (int y = 0; y < 480; y++)
        for (int x = 0; x < 512; x++) {
            const int g = gl_vram[size_t(y) * W + x] >> 5 & 31;
            between_two += g > 2 && g < 29;
            sum += g / 31.0;
        }
    const double area = std::abs((p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[1].y - p[0].y) * (p[2].x - p[0].x)) / 2;
    put({0x60000000, xy(0, 0), xy(512, 480)});
    send();
    g_exact_mesh();
    read_gl();
    long seams = 0;
    for (int y = 82; y < 366; y++)
        for (int x = 102; x < 386; x++)
            seams += gl_vram[size_t(y) * W + x] != gl_vram[size_t(200) * W + 200];
    tee.gl->upload(0, 0, W, H, soft.vram);
    const bool ok = between_two > 300 && std::abs(sum - area) < area * 0.01 && !seams && gl_ok_here();
    printf("%-44s %s (%ld pixels of both sides, area %.0f of %.0f, %ld pixels in seams)\n", "smooth edges", ok ? "ok" : "FAILED", between_two, sum, area, seams);
    return ok;
}

bool extras_on;
GpuExtras extras;

// The menus' pictures with smooth textures: at scale 1 the middle of a pixel is that of a texel, so what goes texel for pixel is as the PS1 has it,
// and nothing of what lies beside it in the texture shows. Upright ones, mirrored ones, turned ones and rectangles.
bool soft_menu_test()
{
    std::vector<uint32_t> words;
    const auto add = [&](std::initializer_list<uint32_t> w) { words.insert(words.end(), w); };
    prepare();
    send();
    add({0x60000000, xy(0, 0), xy(512, 480)});
    for (int i = 0; i < 600; i++) {
        const Texture &t = textures[rnd(4)];
        const int size = between(1, 60), dx = size, dy = i % 4 == 3 ? size : between(1, 60), x = between(0, 450), y = between(0, 420), u = rnd(256 - dx), v = rnd(256 - dy);
        const auto uv = [&](int right, int down) { return uint32_t((u + right) | (v + down) << 8); };
        if (i % 4 == 0) {
            add({uint32_t(0xE1000000 | t.page(0)), 0x65000000 | colour(), xy(x, y), uv(0, 0) | t.clut() << 16, xy(dx, dy)});
            continue;
        }
        const bool turned = i % 4 == 3, left = rnd(2), up = rnd(2);
        const auto corner = [&](int n) {
            const int right = (n & 1) != left ? dx : 0, down = (n >> 1) != up ? dy : 0;
            return turned ? uv(down, right) : uv(right, down);
        };
        add({0x2D000000 | colour(), xy(x, y), corner(0) | t.clut() << 16, xy(x + dx, y), corner(1) | t.page(0) << 16, xy(x, y + dy), corner(2), xy(x + dx, y + dy), corner(3)});
    }
    draw(words.data(), int(words.size()));
    const std::vector<uint16_t> want(soft.vram, soft.vram + size_t(W) * H);
    GpuExtras menu = extras;
    menu.soft_flat = true;
    gpu_extras(menu);
    draw(words.data(), int(words.size()));
    gpu_extras(extras);
    read_gl();
    long wrong = 0;
    for (int y = 0; y < 480; y++)
        for (int x = 0; x < 512; x++) {
            const uint16_t a = want[size_t(y) * W + x], b = gl_vram[size_t(y) * W + x];
            for (int c = 0; c < 15; c += 5)
                if (std::abs((a >> c & 31) - (b >> c & 31)) > 1) {
                    wrong++;
                    break;
                }
        }
    memcpy(soft.vram, want.data(), want.size() * 2);
    tee.gl->upload(0, 0, W, H, soft.vram);
    // Smooth edges of GLES 3 look at the texture where the drawn part of a pixel is: where two halves of a picture meet that is not the middle.
    const bool ok = wrong <= (gpu_gles_is.soft_edges && !gles2 ? 10000 : 0) && gl_ok_here();
    printf("%-44s %s (%ld pixels wrong)\n", "smooth menus, a texel for a pixel", ok ? "ok" : "FAILED", wrong);
    return ok;
}

// Triangles that fade into a colour, with exact points and without, opaque and of all modes
bool haze_test(int scale)
{
    prepare();
    send();
    for (int n = 0; n < 1100; n++) {            // two layers side by side: in more of them the rounding adds up
        const Texture &t = textures[rnd(4)];
        GpuStyle s = {};
        s.textured = rnd(2), s.semi = rnd(2), s.blend = uint8_t(rnd(4)), s.depth = uint8_t(t.depth), s.dither = rnd(2);
        s.page_x = uint16_t(t.page_x), s.page_y = uint16_t(t.page_y), s.clut_x = uint16_t(t.clut_x), s.clut_y = uint16_t(t.clut_y);
        s.clip_x1 = 511, s.clip_y1 = 479;
        const int colour = n / 220;             // so many batches
        s.haze[0] = uint8_t(colour * 50), s.haze[1] = uint8_t(200 - colour * 30), s.haze[2] = 120;
        GpuVertex v[3] = {};
        const int x = n % 550 % 25 * 20 + 10, y = n % 550 / 25 * 20 + 10, exact = rnd(2) && scale == 1;       // a higher scale has no reference for these
        for (GpuVertex &p : v) {
            p.x = int16_t(x + between(-9, 9)), p.y = int16_t(y + between(-9, 9));
            p.r = uint8_t(rnd(256)), p.g = uint8_t(rnd(256)), p.b = uint8_t(rnd(256)), p.haze = uint8_t(rnd(256));
            p.u = uint8_t(x / 4 + (p.x - x) / 2 + 64), p.v = uint8_t(y / 4 + (p.y - y) / 2 + 64);
            if (exact)
                p.exact = {float(p.x) + 0.3f, float(p.y) + 0.4f, 5000};
        }
        tee.triangle(s, v);
    }
    read_gl();
    const Difference all = difference(0, 0, W, H);
    const bool compared = !gpu_gles_is.soft_textures && !gpu_gles_is.soft_edges;
    const bool ok = (!compared || all.far * 1000 <= 512 * 480 * 3) && gl_ok_here();         // as with exact points everywhere
    printf("%-44s %s (%ld pixels by more than a step)\n", "haze", !ok ? "FAILED" : compared ? "ok" : "not compared", all.far);
    tee.gl->upload(0, 0, W, H, soft.vram);
    return ok;
}

// A sprite of white steps, a triangle in its lower left half, drawn in two ways; and, much larger, as a part of the world. An edge at 45 degrees
// comes out straight, with pixels between white and what is there; both ways are the same.
bool parts_test(int scale)
{
    constexpr int N = 16, SHOWN_W = 480, SHOWN_H = 360;
    prepare();
    uint16_t steps[N * N / 4] = {}, clut[16] = {};
    for (int y = 0; y < N; y++)
        for (int x = 0; x <= y; x++)
            steps[y * N / 4 + x / 4] |= uint16_t(1 << x % 4 * 4);
    clut[1] = 0x7FFF;
    tee.upload(512, 0, N / 4, N, steps);
    tee.upload(0, 500, 16, 1, clut);
    put({0x60000000, xy(0, 0), xy(512, 480)});
    send();
    GpuStyle s = {};
    s.textured = s.raw_texture = true, s.page_x = 512, s.clut_y = 500, s.clip_x1 = 511, s.clip_y1 = 479;
    s.sharp = true;
    auto quad = [&](const GpuStyle &how, float x0, float y0, float x1, float y1, int u0, int v0, int u1, int v1, bool exact) {
        GpuVertex v[4] = {};
        for (int i = 0; i < 4; i++) {
            const float x = i & 1 ? x1 : x0, y = i & 2 ? y1 : y0;
            v[i].x = int16_t(x), v[i].y = int16_t(y), v[i].u = uint8_t(i & 1 ? u1 : u0), v[i].v = uint8_t(i & 2 ? v1 : v0), v[i].r = v[i].g = v[i].b = 128;
            if (exact)
                v[i].exact = {x, y, 5000};
        }
        tee.triangle(how, v), tee.triangle(how, v + 1);
    };
    GpuVertex corner = {};
    corner.x = 4, corner.y = 4, corner.r = corner.g = corner.b = 128;
    tee.rect(s, corner, N, N);
    quad(s, 24, 4, 24 + N, 4 + N, 0, 0, N, N, false);
    gpu_gles_window(SHOWN_W, SHOWN_H);
    tee.present({0, 0, SHOWN_W / scale, SHOWN_H / scale, false, true});
    std::vector<uint8_t> shown(size_t(SHOWN_W) * SHOWN_H * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, SHOWN_W, SHOWN_H, GL_RGBA, GL_UNSIGNED_BYTE, shown.data());
    gpu_gles_window(WINDOW_W, WINDOW_H);
    auto at = [&](int x, int y) { return int(shown[(size_t(SHOWN_H - 1 - y) * SHOWN_W + x) * 4 + 1]); };
    long parts = 0, unlike = 0;
    double sum = 0;
    for (int y = 0; y < N * scale; y++)
        for (int x = 0; x < N * scale; x++) {
            const int a = at(4 * scale + x, 4 * scale + y), b = at(24 * scale + x, 4 * scale + y);
            parts += a > 20 && a < 235, unlike += std::abs(a - b) > 8, sum += a / 255.0 / (scale * scale);
        }
    const double half = N * (N + 1) / 2.0;
    const bool sharp_ok = !extras.sharp || (parts >= N && unlike * 100 < N * N * scale * scale && std::abs(sum - half) < 10);
    if (extras.sharp)
        printf("%-44s %s (%ld pixels between two, %ld unlike, %.1f of %.0f texels)\n", "sharp instruments", sharp_ok ? "ok" : "FAILED", parts, unlike, sum, half);
    bool holes_ok = true;
    if (extras.soft_holes && scale == 1) {
        put({0x60000000, xy(0, 0), xy(512, 480)});
        send();
        GpuStyle w = s;
        w.sharp = false, w.holes = true;
        quad(w, 20, 20, 320, 320, 0, 0, N - 1, N - 1, true);
        read_gl();
        long some = 0, all = 0;
        for (int y = 20; y < 320; y++)
            for (int x = 20; x < 320; x++) {
                const int g = gl_vram[size_t(y) * W + x] >> 5 & 31;
                some += g > 2 && g < 29, all += g;
            }
        const double share = double(all) / 31 / (300 * 300);
        holes_ok = some >= 250 && some < 3000 && share > 0.45 && share < 0.58;
        printf("%-44s %s (%ld pixels between two, %.3f drawn)\n", "textures with holes", holes_ok ? "ok" : "FAILED", some, share);
    }
    prepare();
    send();
    tee.gl->upload(0, 0, W, H, soft.vram);
    return sharp_ok && holes_ok && gl_ok_here();
}

bool built_in(int scale, bool poor)
{
    bool ok = true;
    // textures and CLUTs, in the reference and in GL
    prepare();
    upload_random(512, 0, 512, 480);
    upload_random(512, 480, 512, 32);
    send();
    ok &= check("uploads", true);
    if (extras.haze)
        ok &= haze_test(scale);
    if (merged && (extras.sharp || extras.soft_holes))      // before what ends the merging
        ok &= parts_test(scale);

    struct Group {
        const char *name;
        void (*run)();
        bool exact;
    };
    const Group groups[] = {
        {"edges, shared and thin (B+F)", g_edges, true},
        {"flat and gouraud", [] { g_flat_and_gouraud(false); }, true},
        {"flat and gouraud, dithered", [] { g_flat_and_gouraud(true); }, true},
        {"textured polygons", [] { g_textured(false); }, true},
        {"textured polygons, dithered", [] { g_textured(true); }, true},
        {"rectangles", g_rectangles, true},
        {"lines", [] { g_lines(false); }, true},
        {"lines, semi-transparent", [] { g_lines(true); }, false},
        {"blending, untextured", [] { g_blend(false); }, false},
        {"blending, textured", [] { g_blend(true); }, false},
        {"blending, many layers", g_stacks, false},
        {"mask bit", g_mask, false},
        {"clip and offset", g_clip_and_offset, true},
        {"fill, upload, copy", g_areas, true},
        {"render to texture", g_render_to_texture, false},
        {"exact points, a mesh (B+F)", g_exact_mesh, true},
        {"random mix", [] { g_random(3000); }, false},
    };
    for (const Group &g : groups) {
        if ((poor || gles2 || merged) && g.run == g_mask)      // without the copy of the picture the mask is not checked, nor with GLES 2
            continue;
        prepare();
        g.run();
        send();
        if (gpu_gles_is.full_colour)
            slack = g.exact ? A_STEP : NOT_COMPARED;
        if (gpu_gles_is.soft_edges && g.run != g_rectangles && g.run != g_areas)
            slack = NOT_COMPARED;           // even triangles with whole coordinates have smooth edges
        ok &= check(g.name, g.exact);
        slack = AS_PS1;
    }
    if (gpu_gles_is.soft_textures && scale == 1)
        ok &= soft_textures_test(), ok &= soft_menu_test();
    if (gpu_gles_is.soft_edges && scale == 1)
        ok &= soft_edges_test();
    ok &= squeeze_test(scale);
    if (television)
        return ok & television_test();
    ok &= window_test(scale);
    if (!poor && !gpu_gles_is.full_colour)  // poor draws at a lower scale than asked for, full colour is not the PS1's
        for (bool stretched : {false, true})
            ok &= flat_pictures_test(scale, stretched);

    // the application away and back, with a new context
    gpu_gles_suspend();
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
    if (!make_context()) {
        printf("no second context\n");
        return false;
    }
    gpu_gles_resume(true);
    gpu_gles_window(WINDOW_W, WINDOW_H);
    ok &= check("suspend and resume", true);
    // What was read is the side that VRAM was put back into. A copy onto itself makes it come from the picture's side.
    prepare();
    put({0x80000000, xy(0, 0), xy(0, 0), xy(0, 0)});
    send();
    ok &= check("suspend and resume, the picture", true);

    // time for a picture's worth of primitives, the GL side alone
    tee.gl->upload(0, 0, W, H, soft.vram);
    prepare();
    gpu_init(tee.gl);
    environment(0, false);
    area(0, 0, 511, 479);
    send();
    glFinish();
    auto start = std::chrono::steady_clock::now();
    for (int frame = 0; frame < 30; frame++) {
        g_random(2000);
        send();
        tee.gl->present({0, 0, 320, 240, false, true});
    }
    glFinish();
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    printf("2000 random primitives and present: %.1f ms\n", ms / 30);
    return ok;
}

// ---- a recorded file ---------------------------------------------------------------
// The picture as the window shows it.
bool write_window(const char *path, const GpuDisplay &d)
{
    tee.gl->present(d);
    std::vector<uint8_t> shown(size_t(surface_w) * surface_h * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, surface_w, surface_h, GL_RGBA, GL_UNSIGNED_BYTE, shown.data());
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    fprintf(f, "P6\n%d %d\n255\n", surface_w, surface_h);
    for (int y = surface_h - 1; y >= 0; y--)
        for (int x = 0; x < surface_w; x++)
            fwrite(&shown[(size_t(y) * surface_w + x) * 4], 1, 3, f);
    return fclose(f) == 0;
}

// The drawing of a recording with exact points: how many pixels may differ by more than a step, of a thousand that were drawn. The edges
// and the halves between two texels fall as the GPU's own arithmetic has it.
constexpr long EXACT_FAR = 10;

// The clock the graphics chip has just now in MHz, 0 if the phone does not tell
int gpu_clock()
{
    for (const char *path : {"/sys/kernel/gpu/gpu_clock", "/sys/class/kgsl/kgsl-3d0/clock_mhz"})
        if (FILE *f = fopen(path, "r")) {
            int n = 0;
            const int got = fscanf(f, "%d", &n);
            fclose(f);
            if (got == 1)
                return n > 100000 ? n / 1000 : n;
        }
    return 0;
}

struct Piece {
    std::vector<uint32_t> words;
    std::vector<Exact> exact;
};
int time_it(const std::vector<Piece> &pieces, int pictures, const GpuDisplay &shown)
{
    using Clock = std::chrono::steady_clock;
    GLsync fences[2] = {};
    int rounds = 0, clock_sum = 0, clocks = 0;
    double busy = 0;
    gpu_init(tee.gl);
    Clock::time_point start;
    for (int i = 0; ; i++) {
        if (i == 20)                            // the chip has its speed by now
            glFinish(), gpu_gles_work = {}, start = Clock::now(), rounds = 0, busy = 0;
        const auto from = Clock::now();
        if (i > 20 && std::chrono::duration<double>(from - start).count() > 5)
            break;
        for (const Piece &p : pieces)
            draw(p.words.data(), int(p.words.size()), p.exact.data());
        tee.gl->present(shown);
        busy += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
        GLsync &fence = fences[i % 2];
        if (fence)
            glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000), glDeleteSync(fence);
        fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        rounds++;
        if (i % 8 == 0)
            clock_sum += gpu_clock(), clocks++;
    }
    glFinish();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count(), n = double(rounds) * pictures;
    printf("%.2f ms a picture (%.2f of the processor), %d MHz, %.0f batches, %.1f turns\n", ms / n, busy / n, clock_sum / clocks, gpu_gles_work.batches / n,
           gpu_gles_work.turns / n);
    return 0;
}

// What the game has just drawn, as a picture that is shown several times. allowed: of a thousand pixels, those that may be others than the software's
bool drawn_again(GpuQueue &keeper, const GpuDisplay &d, int allowed)
{
    Scene s;
    SceneView &view = s.view[0];
    s.step = 0;
    view.there = true;
    for (int i = 0; i < 3; i++)
        view.at.turn[4 * i] = 1;
    view.lens = (float)d.w * 0.6f, view.x = (float)d.w / 2, view.y = (float)d.h / 2;
    keeper.present(d);
    keeper.note(s);
    GpuQueue::Picture p;
    p.racing = true;
    keeper.keep(p, s);
    bool ok = keeper.refresh(0);
    read_gl();
    const std::vector<uint16_t> once = gl_vram;
    difference(d.x, d.y, d.w, d.h).print("drawn once");
    for (int i = 1; i < 4; i++)
        ok &= keeper.refresh(i * 0.004);
    read_gl();
    long other = 0;
    int most = 0;
    for (size_t i = 0; i < once.size(); i++)
        if (once[i] != gl_vram[i]) {
            other++;
            for (int c = 0; c < 15; c += 5)
                most = std::max(most, std::abs((once[i] >> c & 31) - (gl_vram[i] >> c & 31)));
        }
    printf("%-44s %s (%ld pixels are others, by %d at most)\n", "once more where it is", other > 5 ? "FAILED" : "ok", other, most);
    ok &= other <= 5;                       // a pixel just at an edge may fall to the other side, as the rest of the memory is not drawn again
    s.step = 2, s.time = 2 / 64.0;
    const double a = 0.02, r = 0.03, turn[9] = {cos(a) * cos(r), sin(r), -sin(a), -cos(a) * sin(r), cos(r), 0, sin(a), 0, cos(a)};
    std::copy(turn, turn + 9, view.at.turn);
    view.at.place[0] = 0.1, view.at.place[1] = -0.05, view.at.place[2] = 1.1;
    keeper.note(s);
    for (int i = 4; i < 14; i++) {
        keeper.refresh(i * 0.008);
        read_gl();
        const Difference far = difference(d.x, d.y, d.w, d.h);
        const long part = far.far * 1000 / (d.w * d.h);
        const bool same = part <= allowed;
        printf("the camera at %.2f of the way: %ld of a thousand pixels differ%s\n", keeper.shown().view[0].at.place[2] / 1.1, part, same ? "" : ", FAILED");
        ok &= same;
    }
    if (keeper.shown().view[0].at.place[2] <= 0.3)
        printf("the camera has not moved, FAILED\n"), ok = false;
    return ok && gl_ok_here();
}

int from_file(const char *path, bool step, const char *dump, const char *window, bool with_exact, int scale, int pictures, GpuQueue *keeper)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("cannot open %s\n", path);
        return 2;
    }
    std::vector<uint8_t> bytes;
    uint8_t part[65536];
    for (size_t n; (n = fread(part, 1, sizeof part, f)) > 0;)
        bytes.insert(bytes.end(), part, part + n);
    fclose(f);

    // GPUR: the state, VRAM, words. GPUY: the state, VRAM, the part of it that is shown, pieces as tools/headless/main.cpp writes them
    size_t at = 0;
    const bool pieces = bytes.size() >= 4 && !memcmp(bytes.data(), "GPUY", 4);
    int32_t shown[4] = {0, 0, 320, 240};
    if (pieces || (bytes.size() >= 4 && !memcmp(bytes.data(), "GPUR", 4))) {
        const size_t header = 4 + 96 + size_t(W) * H * 2 + (pieces ? sizeof shown : 0);
        if (bytes.size() < header) {
            printf("the file is cut short\n");
            return 2;
        }
        gpu_load_state(&bytes[4]);
        std::vector<uint16_t> vram(size_t(W) * H);
        memcpy(vram.data(), &bytes[100], vram.size() * 2);
        if (extras_on) {
            gpu_load_memory(vram.data());
            gpu_extras(extras);
            gpu_haze_depth(87040);          // the longest view
            gpu_wide_race(true);
        }
        tee.upload(0, 0, W, H, vram.data());
        if (pieces)
            memcpy(shown, &bytes[header - sizeof shown], sizeof shown);
        at = header;
    }
    if (pieces) {
        std::vector<uint32_t> words;
        std::vector<Exact> exact;
        long points = 0;
        std::vector<Piece> kept;
        auto get = [&](void *to, size_t n) {
            if (n > bytes.size() - at) {
                printf("the file is cut short\n");
                exit(2);
            }
            memcpy(to, &bytes[at], n);
            at += n;
        };
        gpu_exact(with_exact);
        const size_t first = at;
        for (int again = keeper ? 3 : extras.haze && !pictures; at < bytes.size() || again--;) {        // the sky is hazy from the second picture on
            if (at >= bytes.size()) {
                at = first;
                if (keeper) {               // the renderer draws a place in a way of its own once it has been on the screen, and once it has been read
                    keeper->present({shown[0], shown[1], shown[2], shown[3], false, true}), keeper->picture({});
                    read_gl();
                }
            }
            uint32_t count = 0, known = 0, word = 0;
            get(&count, 4);
            words.resize(std::min<size_t>(count, bytes.size()));
            get(words.data(), words.size() * 4);
            exact.assign(words.size(), Exact{});
            get(&known, 4);
            points += known;
            for (uint32_t i = 0; i < known; i++) {
                Exact e;
                get(&word, 4);
                get(&e, 16);
                e.owner = keeper && e.z > 0 ? owner_of(0) : 0;
                if (word < exact.size())
                    exact[word] = e;
            }
            if (pictures)
                kept.push_back({words, exact});
            else
                draw(words.data(), int(words.size()), exact.data());
        }
        if (pictures) {
            GpuDisplay d = {};
            d.x = shown[0], d.y = shown[1], d.w = shown[2], d.h = shown[3], d.enabled = true, d.wide = 1;
            return time_it(kept, pictures, d);
        }
        const GpuDisplay d = {shown[0], shown[1], shown[2], shown[3], false, true};
        if (keeper) {
            const bool better = gpu_gles_is.full_colour || gpu_gles_is.soft_textures || gpu_gles_is.soft_edges || extras_on || scale > 1;
            const bool ok = drawn_again(*keeper, d, better ? 1000 : EXACT_FAR * (gles2 ? 2 : 1));
            if (window && !write_window(window, d))
                printf("cannot write %s\n", window);
            printf("%s, %ld primitives, %ld exact points: %s\n", path, tee.primitives, points, ok ? "ok" : "FAILED");
            return ok ? 0 : 1;
        }
        printf("%ld primitives, %ld exact points\n", tee.primitives, points);
        if (window && !write_window(window, d))
            printf("cannot write %s\n", window);
        read_gl();
        Difference all = difference(0, 0, W, H), screen = difference(d.x, d.y, d.w, d.h);
        const long part = screen.far * 1000 / (d.w * d.h);
        // A higher scale has no reference: its pixels lie between those of the PS1
        const bool better = gpu_gles_is.full_colour || gpu_gles_is.soft_textures || gpu_gles_is.soft_edges || extras_on;     // than there is anything to compare with
        const bool ok = better ? true : !with_exact ? (gles2 ? all.far <= 500 : !all.far && !all.mask) : scale > 1 || part <= EXACT_FAR * (gles2 ? 2 : 1);
        printf("%-44s %s\n", path, ok ? "ok" : "FAILED");
        screen.print("the picture");
        if (GLenum e = glGetError()) {
            printf("  GL error %04X\n", e);
            return 1;
        }
        return ok ? 0 : 1;
    }
    std::vector<uint32_t> words((bytes.size() - at) / 4);
    memcpy(words.data(), bytes.data() + at, words.size() * 4);

    if (step) {
        for (size_t i = 0; i < words.size(); i++) {
            long before = tee.primitives;
            draw(&words[i], 1);
            if (tee.primitives == before)
                continue;
            read_gl();
            Difference d = difference(0, 0, W, H);
            if (d.far || d.mask) {
                printf("first difference after the command that ends at word %zu (primitive %ld)\n", i, tee.primitives);
                d.print("VRAM");
                break;
            }
        }
    } else {
        draw(words.data(), int(words.size()));
    }
    printf("%zu words, %ld primitives\n", words.size(), tee.primitives);
    read_gl();
    if (dump) {
        const uint16_t *sides[2] = {soft.vram, gl_vram.data()};
        const char *names[2] = {"_soft.bin", "_gl.bin"};
        for (int i = 0; i < 2; i++) {
            FILE *out = fopen((std::string(dump) + names[i]).c_str(), "wb");
            if (out) {
                fwrite(sides[i], 2, size_t(W) * H, out);
                fclose(out);
            }
        }
    }
    Difference all = difference(0, 0, W, H);
    check(path, false);
    return all.far || all.mask ? 1 : 0;
}

}   // namespace

int main(int argc, char **argv)
{
    int scale = 1;
    bool step = false;
    GpuBetter better;
    bool with_exact = true, poor = false, apart = false, again = false;
    int pictures = 0, fps = -1;
    const char *path = nullptr, *dump = nullptr, *window = nullptr;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--scale") && i + 1 < argc)
            scale = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            rng_state = uint32_t(atoi(argv[++i])) | 1;
        else if (!strcmp(argv[i], "--step"))
            step = true;
        else if (!strcmp(argv[i], "--poor"))
            poor = true, gpu_gles_pretend(2, false);
        else if (!strcmp(argv[i], "--few-bits"))
            gles2 = true, gpu_gles_pretend(6, true, true);
        else if (!strcmp(argv[i], "--gles2"))
            gles2 = true;
        else if (!strcmp(argv[i], "--full"))
            better.full_colour = true;
        else if (!strcmp(argv[i], "--soft"))
            better.soft_textures = true;
        else if (!strcmp(argv[i], "--edges"))
            better.soft_edges = true;
        else if (!strcmp(argv[i], "--television"))
            better.television = television = true;
        else if (!strcmp(argv[i], "--extras") && i + 1 < argc) {
            const std::string letters = argv[++i];
            const auto has = [&](char letter) { return letters.find(letter) != std::string::npos; };
            extras_on = true, extras = {has('h'), has('l'), has('s'), has('t')};
            better.haze = extras.haze, better.sharp = extras.sharp, better.soft_holes = extras.soft_holes;
        }
        else if (!strcmp(argv[i], "--queue"))
            apart = true;
        else if (!strcmp(argv[i], "--again"))
            again = true;
        else if (!strcmp(argv[i], "--deep"))
            gpu_gles_true_depth(true);
        else if (!strcmp(argv[i], "--draw-hidden"))
            gpu_gles_skip_hidden(false);
        else if (!strcmp(argv[i], "--merge"))
            merged = true;
        else if (!strcmp(argv[i], "--whole"))
            with_exact = false;
        else if (!strcmp(argv[i], "--window") && i + 1 < argc)
            window = argv[++i], surface_w = 1440, surface_h = 1080;
        else if (!strcmp(argv[i], "--time") && i + 1 < argc)
            pictures = atoi(argv[++i]), surface_w = 2400, surface_h = 1080;
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc)
            fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc)
            dump = argv[++i];
        else
            path = argv[i];
    }
    setvbuf(stdout, nullptr, _IOLBF, BUFSIZ);
    if (pictures)
        merged = true;
    else if (gles2)
        context_version = 2;                    // to time it takes a fence, which is of 3
    gpu_gles_merge(merged);
    if (!open_egl()) {
        printf("no OpenGL ES context (EGL error %04X)\n", unsigned(eglGetError()));
        return 2;
    }
    printf("%s, %s; scale %d%s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), scale, gles2 ? ", the GLES 2 backend" : "");
    tee.gl = gpu_gles_create(scale, gles2, better);
    if (!tee.gl)
        return 2;
    if (apart)
        tee.gl = queue = new GpuQueue(*tee.gl);
    tee.soft = &soft;
    gpu_gles_window(surface_w, surface_h);
    gpu_gles_fps(fps);
    GpuQueue keeper(tee);
    if (again)
        keeper.alone(true), gpu_fast(true);
    gpu_init(again ? (GpuBackend *)&keeper : &tee);
    if (path)
        return from_file(path, step, dump, window, with_exact, scale, pictures, again ? &keeper : nullptr);
    bool ok = built_in(scale, poor);
    if (gles2)
        printf("%ld pixels in all are more than a step beside\n", drawn_wrong);
    if (queue)
        printf("drawn on another thread %ld times\n", handed);
    printf(ok ? "all agree\n" : "there are differences\n");
    return ok ? 0 : 1;
}
