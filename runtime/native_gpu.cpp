// The lowest layer of libgpu. The game's own libgpu above it makes the packets and settings and hands them to these, as it did to the
// hardware; each is done at once, only its end is told later.
#include <cstdio>
#include <vector>

#include "addresses.h"
#include "events.h"
#include "gpu.h"
#include "gpu_queue.h"
#include "port.h"

namespace {
constexpr u64 DRAW_CYCLES = 20000;              // till the end of drawing is told, about 0.6 ms
constexpr u32 DRAW_CALLBACK = at(0x8010DFC0);       // DrawSyncCallback's handler
constexpr u32 DRAW_ASKED = at(0x8010DFBC);          // it is to be called when all is drawn
constexpr u32 CONTROL_COPY = at(0x8012C374);        // libgpu keeps the last value of each GP1 command

struct { u32 start, across, down, mode; bool off; } g_screen = {0, 0xC60260, 0x3FC10, 0, true};

bool g_new_picture;                             // the game has turned to its other picture since the last show
int g_unseen;                                   // pictures that were replaced before they were shown

GpuDisplay display()
{
    static const int PIXEL[4] = {10, 8, 5, 4};  // the picture's width is given in dots of the video clock
    GpuDisplay d;
    d.x = g_screen.start & 0x3FF;
    d.y = g_screen.start >> 10 & 0x1FF;
    d.w = (int)((g_screen.across >> 12 & 0xFFF) - (g_screen.across & 0xFFF)) / (g_screen.mode & 0x40 ? 7 : PIXEL[g_screen.mode & 3]);
    d.w = (d.w + 2) & ~3;
    d.h = (int)((g_screen.down >> 10 & 0x3FF) - (g_screen.down & 0x3FF)) << ((g_screen.mode & 0x24) == 0x24);
    d.rgb24 = g_screen.mode & 0x10;
    d.enabled = !g_screen.off && d.w > 0 && d.h > 0;
    d.wide = gpu_picture_width(d);
    d.photo = gpu_is_photo(d);
    return d;
}

struct Rect { int x, y, w, h; };
Rect rect_at(u32 a, int max_w, int max_h)       // the game's RECT, cut as libgpu does it
{
    Rect r = {(s16)LH(a), (s16)LH(a + 2), (s16)LH(a + 4), (s16)LH(a + 6)};
    r.w = r.w < 0 ? 0 : r.w > max_w ? max_w : r.w;
    r.h = r.h < 0 ? 0 : r.h > max_h ? max_h : r.h;
    SH(a + 4, r.w);
    SH(a + 6, r.h);
    return r;
}
}

bool gpu_new_picture() { return g_new_picture; }
int gpu_unseen() { return g_unseen; }

void gpu_show()
{
    g_new_picture = false;
    gpu_backend()->present(display());          // every time: the window has several pictures by turns, an old one would come up
    host_frame();
}

// A picture of a race that is to be shown several times. The game has turned to the one before it at the beginning of the drawing; this one is
// at x, y, and nobody has to wait till the next one is done.
void gpu_keep_picture(const Scene &s, int x, int y)
{
    g_new_picture = false;
    const u32 was = g_screen.start;
    g_screen.start = (u32)(x & 0x3FF) | (u32)(y & 0x1FF) << 10;
    gpu_backend()->present(display());
    g_screen.start = was;
    GpuQueue::Picture p;
    p.racing = true;
    g_fast->keep(p, s);
}

void gpu_draw_done(Ctx &c)
{
    if (LW(DRAW_ASKED) && LW(DRAW_CALLBACK)) {
        SW(DRAW_ASKED, 0);
        ev_interrupt(c, LW(DRAW_CALLBACK));
    }
}

// (function, its argument, bytes to copy of what it points to, second argument): libgpu's queue
void N_GpuQueue(Ctx &c)
{
    u32 function = c.r[4];
    SW(DRAW_ASKED, 1);
    c.r[4] = c.r[5];
    c.r[5] = c.r[7];
    psx_call(c, function);
    ev_schedule(EV_DRAW_DONE, DRAW_CYCLES);
    c.r[2] = 0;
}
void N_GpuRunQueue(Ctx &c) { c.r[2] = 0; }
void N_GpuSync(Ctx &c) { c.r[2] = 0; }          // nothing is ever left to draw

void N_GpuReset(Ctx &c)
{
    if ((c.r[4] & 7) == 0 || (c.r[4] & 7) == 5)
        g_screen = {0, 0xC60260, 0x3FC10, 0, true};
    c.r[2] = 0;                                 // the kind of GPU: the first one, with 1024x512 of memory
}

void N_GpuControl(Ctx &c)
{
    u32 v = c.r[4], command = v >> 24, x = v & 0xFFFFFF;
    SB(CONTROL_COPY + command, v);
    switch (command) {
    case 3: g_screen.off = x & 1; break;
    case 4: break;                              // the direction of transfers
    case 5:
        if (g_screen.start != x) {
            g_unseen += g_new_picture;
            g_new_picture = true;
        }
        g_screen.start = x;
        break;
    case 6: g_screen.across = x; break;
    case 7: g_screen.down = x; break;
    case 8: g_screen.mode = x; break;
    default: psx_fatal(&c, "GPU control word %08X", v);
    }
}

void N_GpuWrite(Ctx &c)
{
    std::vector<u32> words(c.r[5]);
    for (size_t i = 0; i < words.size(); i++)
        words[i] = LW(c.r[4] + 4 * (u32)i);
    gpu_gp0(words.data(), (int)words.size());
    c.r[2] = 0;
}
void N_GpuList(Ctx &c)
{
    gpu_list(c.r[4]);
}

void gpu_load(int x, int y, int w, int h, const u16 *pixels)
{
    if (gpu_wide_put(x, y, w, h, pixels))
        return;
    std::vector<u32> words = {0xA0000000, (x & 0xFFFF) | (u32)y << 16, (u32)w | (u32)h << 16};
    for (int i = 0; i < (w * h + 1) / 2; i++)
        words.push_back(pixels[2 * i] | (u32)pixels[2 * i + 1] << 16);
    gpu_gp0(words.data(), (int)words.size());
    gpu_wide_over(x, y, w, h);
}
void N_GpuLoad(Ctx &c)
{
    Rect r = rect_at(c.r[4], 1024, 512);
    c.r[2] = -1;
    if (!r.w || !r.h)
        return;
    c.r[2] = 0;
    std::vector<u16> pixels((size_t)(r.w * r.h + 1) & ~(size_t)1);
    for (size_t i = 0; i < pixels.size(); i++)
        pixels[i] = (u16)LH(c.r[5] + 2 * (u32)i);
    gpu_load(r.x, r.y, r.w, r.h, pixels.data());
}
void N_GpuStore(Ctx &c)
{
    Rect r = rect_at(c.r[4], 1024, 512);
    c.r[2] = -1;
    if (!r.w || !r.h)
        return;
    std::vector<u16> pixels(r.w * r.h);
    gpu_backend()->read(r.x & 0x3FF, r.y & 0x1FF, r.w, r.h, pixels.data());
    for (size_t i = 0; i < pixels.size(); i++)
        SH(c.r[5] + 2 * (u32)i, pixels[i]);
    c.r[2] = 0;
}
// (RECT, colour): libgpu takes the GPU's own fill if the area lies on its steps of 64, else a rectangle without a clip; the same here
void N_GpuClear(Ctx &c)
{
    Rect r = rect_at(c.r[4], 1023, 511);
    u32 colour = c.r[5] & 0xFFFFFF, corner = (r.x & 0xFFFF) | (u32)r.y << 16, size = (u32)r.w | (u32)r.h << 16;
    if ((r.x | r.w) & 0x3F) {
        u8 state[96];
        gpu_save_state(state);
        const u32 words[] = {0xE3000000, 0xE4FFFFFF, 0xE5000000, 0xE6000000, 0x60000000 | colour, corner, size};
        gpu_gp0(words, 7);
        gpu_load_state(state);
        const u32 mask = 0xE6000000;
        gpu_gp0(&mask, 1);
    } else {
        const u32 words[] = {0xE6000000, 0x02000000 | colour, corner, size};
        gpu_gp0(words, 4);
    }
    gpu_wide_over(r.x, r.y, r.w, r.h);
    c.r[2] = 0;
}
// An empty list: each entry leads to the one before it
void N_GpuClearOTagR(Ctx &c)
{
    u32 table = c.r[4], count = c.r[5];
    for (u32 i = 1; i < count; i++)
        SW(table + 4 * i, (table + 4 * i - 4) & 0xFFFFFF);
    if (count)
        SW(table, 0xFFFFFF);
    c.r[2] = count;
}

// ---- exact points ----------------------------------------------------------------
// The world's near quadrangles are drawn in pieces. The game goes from whole numbers to whole numbers there: a corner's place before the
// camera, the middle of two such, its point on the screen. With exact points that would leave gaps beside a neighbour that is drawn as a
// whole, so the exact points of the pieces are worked out from those of the corners: a middle point is then on the straight line between.
// A record of a point is 20 bytes, the place at 0 and the screen's point at 8.
void T_SplitNear(Ctx &c);
void T_MiddlePoint(Ctx &c);

// (texture, sides, work area): the drawing of a quadrangle in pieces. The places are taken four times as large as in the projection of the
// whole, whose points are at 31Ch: that looks the same but for the depth, which stays that of the whole here. See SXY_PIECE too.
void N_SplitNear(Ctx &c)
{
    static const u32 CORNERS[4][2] = {{0x31C, 0xB4}, {0x320, 0xC8}, {0x328, 0xDC}, {0x324, 0xF0}};
    for (const u32 *corner : CORNERS) {
        const ScreenPoint *whole = psx_point(c.r[6] + corner[0]);
        ScreenPoint *record = psx_point(c.r[6] + corner[1]);
        if (!whole || !record)
            continue;
        record->exact = whole->word == LW(c.r[6] + corner[0]) ? whole->exact : Exact{};
    }
    T_SplitNear(c);
}

// (record, record, record): the first becomes the middle of the other two
//
// A piece of 8 m before the camera and nearer is split, at 5 and at 2 m once more, and each time the road's texture jumped: the game rounds the
// texture's coordinates in the middle to whole texels, and it takes the middle of the whole on that diagonal along which the GPU does not
// draw. With full detail the parts show what the whole does. That is seen with exact points only.
void N_MiddlePoint(Ctx &c)
{
    constexpr u32 AFTER_CENTRE = at(0x800B0C84);
    if (g_look.detail && c.r[31] == AFTER_CENTRE)
        c.r[5] = c.r[19], c.r[6] = LW(c.r[29] + 0x8C);      // the caller's second and fourth corner instead of its first and third
    const ScreenPoint *a = psx_point(c.r[5] + 8), *b = psx_point(c.r[6] + 8);
    if (ScreenPoint *to = psx_point(c.r[4])) {
        to->exact = {};
        if (a && b && a->exact.z != 0 && b->exact.z != 0 && a->word == LW(c.r[5] + 8) && b->word == LW(c.r[6] + 8)) {
            const float z = a->exact.z + b->exact.z;
            if (z != 0)
                to->exact = {(a->exact.x * a->exact.z + b->exact.x * b->exact.z) / z, (a->exact.y * a->exact.z + b->exact.y * b->exact.z) / z, z / 2, 0, 0, a->exact.owner};
        }
    }
    const u32 to = c.r[4], one = c.r[5], other = c.r[6];
    T_MiddlePoint(c);
    ScreenPoint *middle = psx_point(to);
    if (!g_look.detail || !middle || !a || !b)
        return;
    const auto texel = [](u32 record, int fraction) { return 256 * (int)LB(record) + fraction; };
    middle->exact.u = (s16)((texel(one + 0x10, a->exact.u) + texel(other + 0x10, b->exact.u)) / 2 - texel(to + 0x10, 0));
    middle->exact.v = (s16)((texel(one + 0x11, a->exact.v) + texel(other + 0x11, b->exact.v)) / 2 - texel(to + 0x11, 0));
}

void T_Race(Ctx &c);
void N_Race(Ctx &c)
{
    gpu_wide_race(true);
    T_Race(c);
    gpu_wide_race(false);
}
