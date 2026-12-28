// The PS1's GPU as the game sees it: a list of GP0 commands goes in, a backend draws. The state (texture page, window, clip, offset) is
// kept here, so a backend gets primitives that stand on their own.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "gte.h"

struct GpuVertex {
    int16_t x, y;               // in VRAM, the drawing offset is already added
    uint8_t r, g, b;
    uint8_t u, v;
    Exact exact;                // the same point before the GTE cut it to whole pixels, and its depth; see gpu_exact()
    uint8_t haze;               // how much of the colour there gives way to GpuStyle::haze, of 255

    float fine_u() const { return (float)u + (float)exact.u / 256; }        // of a triangle with exact points
    float fine_v() const { return (float)v + (float)exact.v / 256; }
};

// The texels that a triangle can show, inclusive.
struct GpuTexels {
    int u0, v0, u1, v1;
    explicit GpuTexels(const GpuVertex p[3], bool flat = false)
    {
        // in 256ths of a texel, as whole numbers: this is asked for every triangle
        const int u[3] = {p[0].u * 256 + p[0].exact.u, p[1].u * 256 + p[1].exact.u, p[2].u * 256 + p[2].exact.u};
        const int v[3] = {p[0].v * 256 + p[0].exact.v, p[1].v * 256 + p[1].exact.v, p[2].v * 256 + p[2].exact.v};
        const auto least = [](const int *n) { const int m = n[0] < n[1] ? n[0] : n[1]; return (m < n[2] ? m : n[2]) >> 8; };
        const auto most = [](const int *n) { const int m = n[0] > n[1] ? n[0] : n[1]; return ((m > n[2] ? m : n[2]) + 255) >> 8; };
        u0 = least(u), v0 = least(v), u1 = most(u), v1 = most(v);
        if (flat) {                     // GpuStyle::flat: what its pixels show on the PS1, and not what lies next to it
            const auto own = [](const int n[3], int a, int b, int c, int &first, int &last) {
                const int low = std::min({n[0], n[1], n[2]}), high = std::max({n[0], n[1], n[2]});
                first = std::max((low + 128) >> 8, std::min({a, b, c}));
                last = std::max(std::min((high + 127) >> 8, std::max({a, b, c})), first);
            };
            own(u, p[0].u, p[1].u, p[2].u, u0, u1);
            own(v, p[0].v, p[1].v, p[2].v, v0, v1);
        }
    }
};

// How a primitive is drawn.
struct GpuStyle {
    bool textured;
    bool raw_texture;           // the texel as it is, not multiplied by the colour
    bool semi;                  // semi-transparent: all of an untextured one, of a textured one the texels with bit 15 set
    bool dither;
    uint8_t blend;              // 0: B/2+F/2, 1: B+F, 2: B-F, 3: B+F/4
    uint8_t depth;              // texture: 0 4-bit, 1 8-bit, 2 15-bit
    uint16_t page_x, page_y;    // the texture page's corner in VRAM
    uint16_t clut_x, clut_y;
    uint8_t window_mask_x, window_mask_y, window_x, window_y;   // the four 5-bit fields of E2h, in steps of 8 texels
    int16_t clip_x0, clip_y0, clip_x1, clip_y1;                 // inclusive
    bool set_mask, check_mask;
    bool sharp;                 // an instrument, for GpuExtras::sharp
    bool holes;                 // it may have texels that are not drawn, for GpuExtras::soft_holes
    uint8_t haze[3];
    bool sky;                   // behind everything, however deep its points are
    bool whole;                 // its exact points are only there to be moved (redraw.h): in the end it is drawn as the PS1 does, from whole pixels
    int16_t to_x, to_y;         // the drawing offset, which is in all of its points
    bool flat;                  // a picture of the menus, for GpuExtras::soft_flat: its points are the PS1's own whole ones, and have no depth
    bool glow;                  // of the glow of a light, for GpuBackend::glows(): the first corner is its middle, and fine_u() fine_v() are how far
                                // from there a place is, GLOW_RIM being where it ends. The colour is that of the middle
};
constexpr float GLOW_RIM = 32;

struct GpuDisplay {
    int x, y, w, h;             // the part of VRAM that is shown; w in pixels of the picture
    bool rgb24;                 // 3 bytes a pixel, from x on
    bool enabled;               // false: a black screen
    float wide = 1;             // how much of its width the picture has (gpu_wide): it is shown 1/wide times as wide as 4:3
    bool photo = false;         // most of it has been loaded and not drawn (gpu_is_photo): it has no more than the PS1's pixels at any scale
};

// What a backend has found out about a polygon and what does not depend on where it is: how its texture is looked at and whether it is solid. A picture
// that is shown several times (gpu_queue.h) has the same polygons each time, only moved. It is the backend's own, and it says itself for how long it holds.
struct GpuMemo {
    bool there = false, semi = false, solid = false;
    uint32_t news = 0, moves = 0;
    alignas(4) uint8_t model[60];       // the vertex that its corners are made from
    // Where its corners are among those that the chip has kept, of it or of its two pieces; round: of which lot, 0: nowhere
    uint32_t round[2] = {};
    uint32_t first[2] = {};
    uint8_t count[2] = {};
};
// How a polygon was drawn, for GpuBackend::again(): the corners and the state of it or of its two triangles. The backend's own, too.
struct GpuPlan {
    uint32_t era = 0;                   // the backend says which one holds; 0: none
    uint32_t first[2] = {};
    uint16_t state[2] = {};
    uint8_t count[2] = {}, parts = 0;
    bool whole() const { return parts && count[0] && (parts == 1 || count[1]); }
};
// The corners of a polygon as Exact has them. Of a triangle the third is there twice.
struct alignas(16) GpuCorners { float x[4], y[4], z[4]; };
enum GpuHow : uint8_t { HOW_HIDDEN, HOW_SHOWN, HOW_BY_HAND };     // by hand: by triangle() or quad(), as at the first time
struct GpuMemory {
    GpuMemo *place = nullptr;           // of the polygon that comes next; nullptr: nothing is to be remembered of it
    GpuPlan *plan = nullptr;            // the same for how it is drawn
    const GpuCorners *expect = nullptr; // where its corners should be, to be compared
    int asked = 0, drew = 0;            // how often exact polygons were given to the backend, and how often some of one was to be seen
    int quick = 0, by_hand = 0, hidden = 0;     // polygons of a picture shown again: those of again(), and the others
    int cut = 0, through = 0;           // of by_hand: near the camera or not to be moved; seen through
    bool check = false;                 // what is remembered is not used but compared with what is found out anew
    uint32_t show = 0;                  // the picture that is drawn, which may be shown again: the same number each time; 0: it will not be
    bool first = false;                 // this is its first time
    int known = 0, checked = 0, wrong = 0;      // polygons
};

// All coordinates in VRAM pixels, 1024x512, 16 bits: bit 15 mask, then 5 bits each of blue, green, red (red lowest).
// Areas of fill, upload, copy and read wrap round at the edges and take no notice of the clip.
struct GpuBackend {
    GpuMemory memory;
    virtual ~GpuBackend() {}
    // With exact points (z is not 0, in all three or in none) the triangle is not the PS1's: pixel n covers n..n+1, one is drawn if its middle
    // is inside, and texture and colour go with the depth.
    virtual void triangle(const GpuStyle &s, const GpuVertex v[3]) = 0;
    // The triangles 0 1 2 and 1 2 3, which have only the side between them in common
    virtual void quad(const GpuStyle &s, const GpuVertex v[4]) { triangle(s, v), triangle(s, v + 1); }
    virtual void rect(const GpuStyle &s, const GpuVertex &corner, int w, int h) = 0;    // u, v go up by 1 a pixel, and wrap at 256
    virtual void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) = 0;   // both ends are drawn
    virtual void fill(int x, int y, int w, int h, uint16_t colour) = 0;
    virtual void upload(int x, int y, int w, int h, const uint16_t *pixels) = 0;
    virtual void copy(int from_x, int from_y, int x, int y, int w, int h) = 0;
    virtual void read(int x, int y, int w, int h, uint16_t *pixels) = 0;
    // Whether it can do GpuStyle::glow: light falls off with (1 - t * t) * (1 - t * t), t being 1 at the rim
    virtual bool glows() const { return false; }
    // What follows is drawn width times as wide, with the column `still` (in VRAM) where it was. (1, 0) ends it.
    virtual void squeeze(float width, float still) { (void)width, (void)still; }
    // A race begins: nothing of what the menu has drawn is looked at any more.
    virtual void race() {}
    // For a picture that is shown again: polygons that have been drawn before (GpuMemory::plan) are drawn once more with other places, all at once.
    // Begins with number `from` and gives the number of the first one that it cannot draw so: that one goes by hand. quick(): it can do that at all.
    virtual bool quick() const { return false; }
    virtual int again(const GpuHow *how, const GpuCorners *at, const GpuPlan *plans, int from, int to) { (void)how, (void)at, (void)plans, (void)to; return from; }
    virtual void mistaken(const char *what) { (void)what, memory.wrong++; }     // GpuMemory::check has found something
    virtual void present(const GpuDisplay &d) = 0;                                      // the picture is ready: show it
};

void gpu_init(GpuBackend *backend);             // and the state as after GP1(00h)
GpuBackend *gpu_backend();
// GP0 commands, whole ones: a packet of a list or several commands in a row. A0h, 80h, C0h, 02h, primitives, E1h-E6h.
// exact: for each word that is a point on the screen the exact one, as the GTE gives it; z is 0 where there is none.
void gpu_gp0(const uint32_t *words, int count, const Exact *exact = nullptr);
// Whether polygons are drawn with exact points where all of theirs are known: without the jitter of points that jump from pixel to pixel
// and of textures that take no notice of the depth. Off: as the PS1 draws. Lists take the points from ScreenPoint, psx.h.
void gpu_exact(bool on);
// What a race may have that the PS1's has not. The first two are made here, for any backend; for the others it is told what is to be drawn so.
struct GpuExtras {
    bool haze = false;          // the world fades towards the horizon
    bool soft_lights = false;   // the cars' shadows and the glow of their lights without hard edges
    bool sharp = false;         // the instruments with smooth outlines in place of large pixels
    bool soft_holes = false;    // fences, trees: smooth where the texture ends. Only with gpu_exact()
    bool soft_flat = false;     // not of a race but of the menus: their pieces get exact points, for a backend that smooths textures
};
void gpu_extras(const GpuExtras &extras);
// For a race whose pictures are shown several times (redraw.h). gpu_fast: there may be such ones, so all has exact points, even if they are not
// drawn by them. gpu_keep: what comes now is one of them, and what has an owner is told with its exact points (GpuStyle::whole). wider: so many
// times as much is drawn to the sides as is shown, as the cameras are moved afterwards.
void gpu_fast(bool on);
void gpu_keep(bool on, float wider = 1, float nearby = 0);
void gpu_haze_depth(float depth);               // how far the world is drawn, as Exact::z has it
// The sky and the hills around the track have depths of their own, unlike the world's. They are told by this: theirs are so many times as large.
constexpr float SKY_FAR = 1048576;
void gpu_load_memory(const uint16_t *vram);     // for a recording: 1024x512, what was loaded before it began
// For a window wider than 4:3: in a race the GTE gives a picture of `width` of its width (gte_width), and the window stretches it back. Then the
// instruments, which are flat, are drawn squeezed by as much, each group of them with the edge or the middle it belongs to.
void gpu_wide(float width);                     // 1: the picture is 4:3
void gpu_wide_view(bool mirror = false);        // a view of the race begins: from here on the GTE has that width. The mirror is an instrument
void gpu_wide_over(int x, int y, int w, int h); // a picture has been put or filled in there
// The pause's window is not drawn: the game puts its pixels into the picture. In a wide one they are drawn squeezed, round its middle.
// false: there is no wide picture there, nothing has been done.
bool gpu_wide_put(int x, int y, int w, int h, const uint16_t *pixels);
// A picture into the video memory, as libgpu's LoadImage puts it; `pixels` is even in number, by one more if need be
void gpu_load(int x, int y, int w, int h, const uint16_t *pixels);
void gpu_wide_race(bool on);                    // whether there is a race: all else stays 4:3
float gpu_picture_width(const GpuDisplay &d);   // for GpuDisplay::wide
bool gpu_is_photo(const GpuDisplay &d);         // for GpuDisplay::photo
// A list as the game links it: a word at each address has the number of words that follow (bits 24-31) and the next address (bits 0-23),
// FFFFFFh ends it. The addresses are the game's, in RAM or scratchpad. Stops with psx_fatal() on a list that never ends.
void gpu_list(uint32_t address);
// For the checks. g_gpu_by_words: each list is copied out and goes through gpu_gp0() as a packet written there would. gpu_lists_check: from now on both
// ways for each list, and a stop where a backend is told something else. Gives how many lists were compared before.
inline bool g_gpu_by_words = false;
int gpu_lists_check(bool on);
// For a recording: gets all that goes to gpu_gp0(), from lists as well. nullptr: nobody.
extern void (*gpu_listener)(const uint32_t *words, int count, const Exact *exact);
void gpu_save_state(void *to96bytes);           // for a record of a run: the state above, in 96 bytes
void gpu_load_state(const void *from96bytes);
