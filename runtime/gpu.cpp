// The GP0 decoder. It keeps the drawing state (E1h-E6h), turns commands into the primitives of gpu.h and hands them to the backend.
// The hardware is described in psx-spx, "Graphics Processing Unit".
#include "gpu.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "psx.h"

namespace {
GpuBackend *backend;
// The six environment words E1h-E6h without their command byte: that is all the state there is between two commands.
uint32_t env[6];
enum { E1, E2, E3, E4, E5, E6 };
// The start of a command whose end has not arrived yet: the GPU takes words one by one and does not care where a packet of a list ends.
std::vector<uint32_t> pending;
bool use_exact;
bool fast, keeping;                     // gpu_fast(), gpu_keep()
float wider = 1, nearby = 0;

float wide = 1;
bool racing;
// The pictures that a world has been drawn into since they were last turned away. The game has two.
struct Picture {
    int x0, y0, x1, y1;
    float width;
    int mirror_x0 = 0, mirror_y0 = 0, mirror_x1 = -1, mirror_y1 = -1;       // the place of the mirror over it, if it has one
};
std::vector<Picture> pictures;

GpuExtras extras;
// VRAM as it was loaded, without what the GPU has drawn: the backends may have theirs in the graphics chip only.
uint16_t memory[512][1024];
uint32_t memory_round = 1;              // another number whenever something has been loaded

int sext11(uint32_t v) { return (int)((v & 0x7FF) ^ 0x400) - 0x400; }

GpuStyle style_now()
{
    GpuStyle s = {};
    uint32_t e1 = env[E1], e2 = env[E2];
    s.blend = (uint8_t)(e1 >> 5 & 3);
    s.depth = (uint8_t)std::min<uint32_t>(e1 >> 7 & 3, 2);      // 3 is reserved and behaves as 15-bit
    s.page_x = (uint16_t)((e1 & 15) * 64);
    s.page_y = (uint16_t)((e1 >> 4 & 1) * 256);                 // bit 11 is for 2 MB of VRAM, which the console does not have
    s.window_mask_x = (uint8_t)(e2 & 31);
    s.window_mask_y = (uint8_t)(e2 >> 5 & 31);
    s.window_x = (uint8_t)(e2 >> 10 & 31);
    s.window_y = (uint8_t)(e2 >> 15 & 31);
    s.clip_x0 = (int16_t)(env[E3] & 0x3FF);
    s.clip_y0 = (int16_t)(env[E3] >> 10 & 0x1FF);
    s.clip_x1 = (int16_t)(env[E4] & 0x3FF);
    s.clip_y1 = (int16_t)(env[E4] >> 10 & 0x1FF);
    s.set_mask = env[E6] & 1;
    s.check_mask = env[E6] >> 1 & 1;
    return s;
}

void set_colour(GpuVertex &v, uint32_t word)
{
    v.r = (uint8_t)word;
    v.g = (uint8_t)(word >> 8);
    v.b = (uint8_t)(word >> 16);
}

void set_position(GpuVertex &v, uint32_t word)
{
    v.x = (int16_t)(sext11(word) + sext11(env[E5]));
    v.y = (int16_t)(sext11(word >> 16) + sext11(env[E5] >> 11));
}

void set_clut(GpuStyle &s, uint32_t uv_word)
{
    s.clut_x = (uint16_t)((uv_word >> 16 & 0x3F) * 16);
    s.clut_y = (uint16_t)(uv_word >> 22 & 0x1FF);
}

// The GPU draws nothing of a triangle or a line with two vertices more than 1023 apart across or 511 down.
bool too_large(const GpuVertex &a, const GpuVertex &b) { return std::abs(a.x - b.x) > 1023 || std::abs(a.y - b.y) > 511; }

// The exact points of a polygon in VRAM, if all of its vertices have one, before the camera. They may be far from the game's: the GTE stops at
// the edges of what it can say, and close to the camera the game rounds places by several pixels. One that is to be moved may lie behind the camera.
bool places_of(const Exact *const *exact, int count, Exact *to, bool &sky, bool moves)
{
    const float to_x = (float)sext11(env[E5]), to_y = (float)sext11(env[E5] >> 11);
    for (int i = 0; i < count; i++)
        if (!(exact[i]->z > 0) && !(moves && exact[i]->z != 0))
            return false;
    sky = exact[0]->z >= SKY_FAR;
    for (int i = 0; i < count; i++)
        to[i] = {exact[i]->x + to_x, exact[i]->y + to_y, sky ? exact[i]->z / SKY_FAR : exact[i]->z, exact[i]->u, exact[i]->v, exact[i]->owner};
    return true;
}

// ---- haze ------------------------------------------------------------------------
// Its colour is that of the sky and the hills behind the track: they are drawn first, so it is known when the world comes.
struct Haze {
    float depth = 0;
    float colour[3] = {};               // 0-255
    bool known = false;
    struct Mean { float sum[3] = {}, count = 0; } hills, dome;     // of what has been drawn of them in this list
};
Haze haze;
constexpr float THIN_AT = 32000, THICK_AT = 51200;      // 500 and 800 m: the air is no thicker for a short view, nor clearer for a long one
constexpr float HILLS_FROM = 4096;      // depths: the dome of clouds is all within 16 m, the ring of hills beyond 200 m

uint16_t texel_of(const GpuStyle &s, int u, int v)
{
    const uint16_t *line = memory[(s.page_y + v) & 511];
    if (s.depth == 2)
        return line[(s.page_x + u) & 1023];
    const int index = s.depth ? line[(s.page_x + u / 2) & 1023] >> (u % 2 * 8) & 255 : line[(s.page_x + u / 4) & 1023] >> (u % 4 * 4) & 15;
    return memory[s.clut_y][(s.clut_x + index) & 1023];
}

void see_sky(const GpuStyle &s, const GpuVertex *v, int count, bool hills)
{
    Haze::Mean &mean = hills ? haze.hills : haze.dome;
    const float own[3] = {(float)v[0].r, (float)v[0].g, (float)v[0].b};
    constexpr int STEPS = 6;
    for (int i = 0; i < (s.textured ? STEPS * STEPS : 1); i++) {
        float c[3] = {own[0], own[1], own[2]};
        if (s.textured) {
            const GpuVertex &a = v[0], &b = v[count - 1];           // opposite corners
            const uint16_t t = texel_of(s, a.u + (b.u - a.u) * (2 * (i % STEPS) + 1) / (2 * STEPS), a.v + (b.v - a.v) * (2 * (i / STEPS) + 1) / (2 * STEPS));
            if (!t)
                continue;
            for (int k = 0; k < 3; k++)
                c[k] = std::min((float)(t >> 5 * k & 31) * 8 * (s.raw_texture ? 1 : own[k] / 128), 255.0f);
        }
        const float weight = s.textured ? 1.0f : (float)(STEPS * STEPS);
        for (int k = 0; k < 3; k++)
            mean.sum[k] += c[k] * weight;
        mean.count += weight;
    }
}

// The sky is done, the world begins.
void mix_haze()
{
    const Haze::Mean hills = haze.hills, dome = haze.dome;
    haze.hills = haze.dome = {};
    if (!hills.count && !dome.count)
        return;
    float to[3], grey = 0;
    const float share = !dome.count ? 1 : !hills.count ? 0 : 0.35f;
    for (int k = 0; k < 3; k++) {
        to[k] = (hills.count ? hills.sum[k] / hills.count * share : 0) + (dome.count ? dome.sum[k] / dome.count * (1 - share) : 0);
        grey += to[k] / 3;
    }
    for (int k = 0; k < 3; k++) {
        to[k] += (grey - to[k]) * 0.4f;                     // the air has less of a colour
        // Slowly: other hills come into the view at every bend.
        haze.colour[k] = haze.known ? haze.colour[k] + (to[k] - haze.colour[k]) * 0.03f : to[k];
    }
    haze.known = true;
}

void set_haze(GpuStyle &s, GpuVertex *v, const Exact *place, int count, bool sky)
{
    if (sky)
        see_sky(s, v, count, place[0].z > HILLS_FROM);
    else if (haze.hills.count || haze.dome.count)
        mix_haze();
    if (!haze.known)
        return;
    for (int k = 0; k < 3; k++)
        s.haze[k] = (uint8_t)haze.colour[k];
    if (!sky) {
        for (int i = 0; i < count; i++) {
            const float t = std::max(place[i].z, 0.0f) / std::clamp(haze.depth, THIN_AT, THICK_AT);
            v[i].haze = (uint8_t)(220 * (1 - std::exp(-2.0f * t * t)));
        }
    } else if (place[0].z > HILLS_FROM) {                   // the hills' foot is in it, the tops are nearly clear
        int foot = 0, top = 255;
        for (int i = 0; i < count; i++)
            foot = std::max<int>(foot, v[i].v), top = std::min<int>(top, v[i].v);
        for (int i = 0; i < count && foot > top; i++)
            v[i].haze = (uint8_t)(40 + 150 * (v[i].v - top) / (foot - top));
    }
}

// ---- soft shadows and lights -----------------------------------------------------
struct Corner { Exact at; int r, g, b, haze; };
GpuVertex vertex_of(const Corner &from)
{
    GpuVertex v = {};
    v.exact = from.at;
    v.x = (int16_t)std::clamp(from.at.x, -2048.0f, 2048.0f), v.y = (int16_t)std::clamp(from.at.y, -2048.0f, 2048.0f);
    v.r = (uint8_t)from.r, v.g = (uint8_t)from.g, v.b = (uint8_t)from.b, v.haze = (uint8_t)from.haze;
    return v;
}
void mesh_triangle(const GpuStyle &s, const Corner &a, const Corner &b, const Corner &c)
{
    const GpuVertex v[3] = {vertex_of(a), vertex_of(b), vertex_of(c)};
    backend->triangle(s, v);
}

// A car's shadow is a rectangle on the ground with a texture of 32 x 64: a dark field with a narrow lighter edge that ends at once. Here it is a
// net over the same ground and a little more, darker and darker from the edge on.
bool soft_shadow(GpuStyle s, const GpuVertex *v, const Exact *place)
{
    constexpr int ACROSS = 13;
    constexpr float WIDTH = 32, LENGTH = 64, ROUND = 9, OUT = 5, IN = 7;
    static const float at[ACROSS] = {-OUT, -2.5f, 0, 2.5f, 5, 8, 0, -8, -5, -2.5f, 0, 2.5f, OUT};       // from one side, the middle, from the other
    GpuVertex net[ACROSS][ACROSS];
    const auto line = [](int i, float size) { return at[i] + (i < ACROSS / 2 ? 0 : i == ACROSS / 2 ? size / 2 : size); };
    for (int j = 0; j < ACROSS; j++)
        for (int i = 0; i < ACROSS; i++) {
            const float u = line(i, WIDTH) / WIDTH, w = line(j, LENGTH) / LENGTH;
            const float share[4] = {(1 - u) * (1 - w), u * (1 - w), (1 - u) * w, u * w};
            float x = 0, y = 0, z = 0, hidden = 0;
            for (int k = 0; k < 4; k++)
                x += share[k] * place[k].x * place[k].z, y += share[k] * place[k].y * place[k].z, z += share[k] * place[k].z, hidden += share[k] * v[k].haze;
            if (z < 16)                     // too near to the camera to go beyond the edges
                return false;
            const float side = std::fabs(u - 0.5f) * WIDTH - (WIDTH / 2 - ROUND), end = std::fabs(w - 0.5f) * LENGTH - (LENGTH / 2 - ROUND);
            const float beyond = std::hypot(std::max(side, 0.0f), std::max(end, 0.0f)) + std::min(std::max(side, end), 0.0f) - ROUND;
            const float t = std::clamp((OUT - beyond) / (OUT + IN), 0.0f, 1.0f), dark = t * t * (3 - 2 * t) * 10 / 16;        // the texture's field is 10 of 31
            net[j][i] = vertex_of({{x / z, y / z, z, 0, 0, place[0].owner}, (int)((float)v[0].r * dark), (int)((float)v[0].g * dark), (int)((float)v[0].b * dark), std::clamp((int)hidden, 0, 255)});
        }
    s.textured = s.raw_texture = false;
    // With true depth a shadow is taken for so much nearer than it is as its pieces are large, from 0.4 m on (Depth::SHADOW, slack_of()). Those that come near
    // to that stay in two halves, each with a size of its own.
    const auto small = [](const GpuVertex *p) {
        const auto x = std::minmax({p[0].exact.x, p[1].exact.x, p[2].exact.x, p[3].exact.x}), y = std::minmax({p[0].exact.y, p[1].exact.y, p[2].exact.y, p[3].exact.y});
        return std::max(x.second - x.first, y.second - y.first) * p[0].exact.z / 256 < 22;
    };
    for (int j = 0; j + 1 < ACROSS; j++)
        for (int i = 0; i + 1 < ACROSS; i++) {
            const GpuVertex cell[4] = {net[j][i], net[j][i + 1], net[j + 1][i], net[j + 1][i + 1]}, other[3] = {cell[2], cell[1], cell[3]};
            if (std::none_of(cell, cell + 4, [](const GpuVertex &p) { return p.r | p.g | p.b; }))
                continue;
            if (!use_exact || small(cell))
                backend->quad(s, cell);
            else
                backend->triangle(s, cell), backend->triangle(s, other);
        }
    return true;
}

// The glow of a light is a fan of 6 or 8 triangles, bright in the middle and black at the rim: a cone, whose corners and tip are seen. Here it is
// a third as large again, round, and falls off as light does. A backend that can reckon that for each pixel gets it as it is, the others as rings.
bool soft_glow(GpuStyle s, const GpuVertex *v, const Exact *place)
{
    const auto black = [](const GpuVertex &p) { return !(p.r | p.g | p.b); };
    if (!black(v[0]) || black(v[1]) || !black(v[2]) || !(place[0].z > 0 && place[1].z > 0 && place[2].z > 0))
        return false;
    constexpr float LARGER = 1.35f;
    constexpr int RINGS = 6;
    const float squeezed = place[1].owner ? wide / wider : wide;
    const float ax = (place[0].x - place[1].x) / squeezed, ay = place[0].y - place[1].y, bx = (place[2].x - place[1].x) / squeezed, by = place[2].y - place[1].y;
    const float a = std::hypot(ax, ay), b = std::hypot(bx, by);
    if (a < 0.01f || b < 0.01f)
        return true;                    // a point
    const float turn = std::clamp((ax * bx + ay * by) / (a * b), 0.0f, 1.0f), half = 2 * std::sqrt((1 + turn) / 2);     // the third way is in the middle of the two
    const float ways[3][2] = {{ax, ay}, {(ax + bx) / half, (ay + by) / half}, {bx, by}};
    if (backend->glows()) {
        // The corners lie so far beyond the rim that the side between two of them does not cut it. All are equally far out, and neighbours have the
        // same ones: a triangle that is too wide for that is two.
        constexpr float OUT = 1.17f, WIDEST = 0.465f;       // of 62 degrees: 1 / cos(31)
        s.glow = true, s.whole = false;                     // it has exact points in any case
        const float at[3][2] = {{1, 0}, {half / 2, std::sqrt(std::max(1 - half * half / 4, 0.0f))}, {turn, std::sqrt(1 - turn * turn)}};
        const Corner middle = {{place[1].x, place[1].y, place[1].z, 0, 0, place[1].owner}, v[1].r, v[1].g, v[1].b, v[1].haze};
        Corner ends[3];
        for (int i = 0; i < 3; i++)
            ends[i] = {{place[1].x + ways[i][0] * squeezed * LARGER * OUT, place[1].y + ways[i][1] * LARGER * OUT, place[1].z, (int16_t)std::lround(at[i][0] * OUT * GLOW_RIM * 256),
                        (int16_t)std::lround(at[i][1] * OUT * GLOW_RIM * 256), place[1].owner}, v[1].r, v[1].g, v[1].b, v[1].haze};
        if (turn > WIDEST)
            mesh_triangle(s, middle, ends[0], ends[2]);
        else
            mesh_triangle(s, middle, ends[0], ends[1]), mesh_triangle(s, middle, ends[1], ends[2]);
        return true;
    }
    const int rings = std::max(a, b) < 1 ? 2 : RINGS;
    Corner before[3], next[3];
    for (int ring = 0; ring <= rings; ring++) {
        const float t = (float)ring / (float)rings, light = (1 - t * t) * (1 - t * t);
        for (int i = 0; i < 3; i++)
            next[i] = {{place[1].x + ways[i][0] * squeezed * LARGER * t, place[1].y + ways[i][1] * LARGER * t, place[1].z, 0, 0, place[1].owner},
                       (int)((float)v[1].r * light + 0.5f), (int)((float)v[1].g * light + 0.5f), (int)((float)v[1].b * light + 0.5f), v[1].haze};
        for (int i = 0; ring && i < 2; i++) {
            if (ring > 1)
                mesh_triangle(s, before[i], before[i + 1], next[i]);
            mesh_triangle(s, next[i], before[i + 1], next[i + 1]);
        }
        std::copy(next, next + 3, before);
    }
    return true;
}

// Whether the triangles 0 1 2 and 1 2 3 lie on the same side of 1-2, one over the other: then their order shows, and they are no quad.
bool folded(const GpuVertex v[4])
{
    const auto side = [&](const GpuVertex &p) {
        const GpuVertex &a = v[1], &b = v[2];
        if (v[0].exact.z > 0)
            return (b.exact.x - a.exact.x) * (p.exact.y - a.exact.y) - (b.exact.y - a.exact.y) * (p.exact.x - a.exact.x);
        return float((b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x));
    };
    const float first = side(v[0]), second = side(v[3]);
    return (first > 0 && second > 0) || (first < 0 && second < 0);
}

bool has_holes(const GpuStyle &s)
{
    if (s.depth == 2)
        return false;                   // the world has none of these
    for (int i = 0; i < (s.depth ? 256 : 16); i++)
        if (!memory[s.clut_y][(s.clut_x + i) & 1023])
            return true;
    return false;
}
bool has_holes_known(const GpuStyle &s)     // the same, looked for once
{
    if (s.depth == 2)
        return false;
    static struct { uint32_t round; bool has; } known[2][512][64];
    auto &k = known[s.depth][s.clut_y][s.clut_x / 16];
    if (k.round != memory_round)
        k = {memory_round, has_holes(s)};
    return k.has;
}
// Instruments are of 16 colours; pictures of more are not.
bool is_sharp(const GpuStyle &s) { return extras.sharp && racing && s.textured && s.depth == 0; }

// Not one pixel of it is inside the clip.
bool beside(const GpuStyle &s, const Exact *p, int count, bool moves)
{
    float nearest = p[0].z;
    for (int i = 0; i < count; i++) {
        if (!(p[i].z > 0))
            return false;
        nearest = std::min(nearest, p[i].z);
    }
    // what is near moves farther on the screen
    const float least = moves ? nearby / nearest : 0;
    const float more_x = moves ? std::max((float)(s.clip_x1 - s.clip_x0) * 0.3f, least) : 0;
    const float more_y = moves ? std::max((float)(s.clip_y1 - s.clip_y0) * 0.3f * wider, least) : 0;
    float x0 = p[0].x, y0 = p[0].y, x1 = x0, y1 = y0;
    for (int i = 1; i < count; i++) {
        x0 = std::min(x0, p[i].x), x1 = std::max(x1, p[i].x);
        y0 = std::min(y0, p[i].y), y1 = std::max(y1, p[i].y);
    }
    return x1 < (float)s.clip_x0 - 1 - more_x || y1 < (float)s.clip_y0 - 1 - more_y || x0 > (float)s.clip_x1 + 2 + more_x || y0 > (float)s.clip_y1 + 2 + more_y;
}

// ---- the menus with smooth textures ----------------------------------------------
// The points of the PS1's pixels as exact ones, all equally deep. The PS1 takes the texel for the upper left corner of a pixel, a backend with
// exact points for its middle: the texture has to go back by half a pixel.
void make_flat(GpuStyle &s, GpuVertex *v, int count)
{
    s.flat = true;
    const int ax = v[1].x - v[0].x, ay = v[1].y - v[0].y, bx = v[2].x - v[0].x, by = v[2].y - v[0].y;
    const float area = (float)(ax * by - ay * bx);
    const auto back = [&](uint8_t GpuVertex::*texel) {
        const float a = (float)(v[1].*texel - v[0].*texel), b = (float)(v[2].*texel - v[0].*texel);
        const float across = a * (float)by - b * (float)ay, down = b * (float)ax - a * (float)bx;
        return s.textured && area != 0 ? (int16_t)std::lround(std::clamp((across + down) / area * -128, -512.0f, 512.0f)) : (int16_t)0;
    };
    const int16_t u = back(&GpuVertex::u), t = back(&GpuVertex::v);
    for (int i = 0; i < count; i++)
        v[i].exact = {(float)v[i].x, (float)v[i].y, 65536, u, t};
}

// ---- pictures that are loaded, as those of a showcase ----------------------------
// Which parts of VRAM, 32 x 16 pixels each, were loaded outside a race, and nothing was drawn over all of them since
uint32_t loaded[32];
void mark_loaded(int x, int y, int w, int h, bool now)
{
    const int part = now ? 0 : 1;       // loaded are only whole ones, drawn over any
    for (int j = (y + (part ? 0 : 15)) / 16; j < 32 && (part ? j * 16 < y + h : j * 16 + 16 <= y + h); j++)
        for (int i = (x + (part ? 0 : 31)) / 32; i < 32 && (part ? i * 32 < x + w : i * 32 + 32 <= x + w); i++)
            loaded[j] = now ? loaded[j] | 1u << i : loaded[j] & ~(1u << i);
}

void draw(const GpuStyle &s, const GpuVertex *v, int count, bool moves)
{
    if (moves) {                        // how large it will be is not known yet
        bool before = true;
        for (int i = 0; i < count; i++)
            before = before && v[i].exact.z > 0;
        if (count == 3 || (before && !folded(v)))
            return count == 3 ? backend->triangle(s, v) : backend->quad(s, v);
        // Which side of a piece of ground is seen is a matter of all four corners (FACE_PLUS). Of a folded one a side always is, so its halves are not asked;
        // of one that is turned away they are, and the second then has to go round the same way as the whole.
        GpuVertex half[2][3] = {{v[0], v[1], v[2]}, {v[1], v[3], v[2]}};
        for (GpuVertex (&one)[3] : half) {
            for (GpuVertex &p : one)
                if ((p.exact.spare & (FACE_PLUS | FACE_MINUS)) && !(p.exact.spare & FACE_AWAY))
                    p.exact.spare = 0;
            backend->triangle(s, one);
        }
        return;
    }
    if (count == 4 && !too_large(v[0], v[1]) && !too_large(v[1], v[2]) && !too_large(v[0], v[2]) && !too_large(v[2], v[3]) && !too_large(v[1], v[3]) &&
        !folded(v))
        return backend->quad(s, v);
    for (int first = 0; first + 3 <= count; first++) {
        const GpuVertex *t = v + first;
        if (!too_large(t[0], t[1]) && !too_large(t[1], t[2]) && !too_large(t[0], t[2]))
            backend->triangle(s, t);
    }
}

void polygon(const uint32_t *w, const Exact *exact)
{
    uint32_t command = w[0];
    bool gouraud = command >> 28 & 1, textured = command >> 26 & 1;
    int count = command >> 27 & 1 ? 4 : 3;
    GpuVertex v[4] = {};
    uint32_t uv[4] = {};
    const Exact *points[4] = {};
    for (int i = 0, at = 0; i < count; i++) {
        // the colour of the first vertex is in the command word itself
        set_colour(v[i], gouraud || i == 0 ? w[at] : command);
        if (gouraud || i == 0)
            at++;
        if (exact)
            points[i] = exact + at;
        set_position(v[i], w[at++]);
        if (textured) {
            uv[i] = w[at++];
            v[i].u = (uint8_t)uv[i];
            v[i].v = (uint8_t)(uv[i] >> 8);
        }
    }
    // The page of a textured polygon stays in the state (bits 0-8 and 11): later rectangles and untextured primitives see it.
    if (textured)
        env[E1] = (env[E1] & ~0x9FFu) | (uv[1] >> 16 & 0x9FF);
    GpuStyle s = style_now();
    s.textured = textured;
    s.raw_texture = textured && (command >> 24 & 1);
    s.semi = command >> 25 & 1;
    s.dither = (env[E1] >> 9 & 1) && !s.raw_texture && (gouraud || textured);
    if (textured)
        set_clut(s, uv[0]);
    Exact place[4];
    bool sky = false;
    bool moves = keeping && exact && points[0]->owner;
    for (int i = 1; moves && i < count; i++)
        moves = points[i]->owner == points[0]->owner;
    const bool world = exact && places_of(points, count, place, sky, moves);
    moves = moves && world;
    uint16_t face = 0;
    for (int i = 0; exact && i < count; i++)
        face |= points[i]->spare;
    if ((face & FACE_AWAY) && !moves)
        return;
    // Beside the picture, as a tenth of all is and more. The sky is looked at all the same, for the colour of the haze; and what is drawn of a
    // shadow or a light may be larger than what the game has.
    if (world && (use_exact || moves) && !sky && !s.semi && beside(s, place, count, moves)) {
        if (racing && extras.haze && (haze.hills.count || haze.dome.count))
            mix_haze();                 // as set_haze() would at the first one that is not the sky
        return;
    }
    for (int i = 0; world && (use_exact || moves) && i < count; i++)
        v[i].exact = place[i], v[i].exact.spare = face;
    s.whole = moves && !use_exact;
    s.to_x = (int16_t)sext11(env[E5]), s.to_y = (int16_t)sext11(env[E5] >> 11);
    s.sky = sky;
    if (world && racing) {
        if (extras.haze)
            set_haze(s, v, place, count, sky);
        if (extras.soft_lights && s.semi && !sky && count == 4 && textured && s.blend == 2 && soft_shadow(s, v, place))
            return;
        if (extras.soft_lights && s.semi && !sky && count == 3 && !textured && gouraud && s.blend == 1 && soft_glow(s, v, place))
            return;
    }
    s.holes = extras.soft_holes && textured && world && use_exact && has_holes(s);
    // an upright one, a texel for each pixel
    s.sharp = !world && count == 4 && v[0].y == v[1].y && v[2].y == v[3].y && v[0].x == v[2].x && v[1].x == v[3].x && v[0].v == v[1].v && v[2].v == v[3].v &&
              v[0].u == v[2].u && v[1].u == v[3].u && std::abs(v[1].u - v[0].u) == std::abs(v[1].x - v[0].x) &&
              std::abs(v[2].v - v[0].v) == std::abs(v[2].y - v[0].y) && is_sharp(s);
    if (extras.soft_flat && !racing && !(world && use_exact))
        make_flat(s, v, count);
    draw(s, v, count, moves);
}

bool is_line_end(uint32_t word) { return (word & 0xF000F000) == 0x50005000; }

// The number of words of a line command, 0 while the end of a poly-line is not there.
size_t line_length(const uint32_t *w, size_t n)
{
    bool gouraud = w[0] >> 28 & 1;
    size_t step = gouraud ? 2 : 1;
    size_t two_vertices = gouraud ? 4 : 3;
    if (!(w[0] >> 27 & 1))
        return two_vertices;
    // the end is looked for only where a third or later vertex would begin
    for (size_t at = two_vertices; at < n; at += step)
        if (is_line_end(w[at]))
            return at + 1;
    return 0;
}

// A line as wide as a pixel, but not made of pixels. It is in front of the world, as all other lines: with a depth of its own it would be behind all of it.
bool fine_line(GpuStyle s, const GpuVertex &a, const GpuVertex &b)
{
    s.flat = true;
    const float dx = (float)(b.x - a.x), dy = (float)(b.y - a.y), length = std::hypot(dx, dy);
    if (length == 0)
        return false;
    // The PS1's line has the pixels of both ends, and a slanted one no more pixels than a straight one. A drop, which may be no longer than one or two,
    // gets as much light as that. The parts of the map's line would show where they meet.
    const bool drop = s.blend != 0;
    const float half = drop ? (std::max(std::fabs(dx), std::fabs(dy)) + 1) / (length + 1) / 2 : 0.5f, beyond = drop ? 0.5f : 0;
    const float ux = dx / length, uy = dy / length;
    const auto corner = [&](const GpuVertex &p, float side, float on) {
        return vertex_of({{(float)p.x + 0.5f - uy * side + ux * on, (float)p.y + 0.5f + ux * side + uy * on, 65536}, p.r, p.g, p.b, 0});
    };
    const GpuVertex v[4] = {corner(a, -half, -beyond), corner(a, half, -beyond), corner(b, -half, beyond), corner(b, half, beyond)};
    backend->quad(s, v);
    return true;
}

void lines(const uint32_t *w, size_t length)
{
    uint32_t command = w[0];
    bool gouraud = command >> 28 & 1, poly = command >> 27 & 1;
    GpuStyle s = style_now();
    s.semi = command >> 25 & 1;
    s.dither = env[E1] >> 9 & 1;        // lines are dithered even when they have one colour
    GpuVertex a = {}, b = {};
    set_colour(a, command);
    set_position(a, w[1]);
    size_t end = poly ? length - 1 : length;
    // The way of the track on the map, and rain and snow, which are of other modes: these where the world is not made of the PS1's pixels either.
    const bool fine = racing && s.semi && (s.blend == 0 ? extras.sharp : use_exact);
    for (size_t at = 2; at < end;) {
        set_colour(b, gouraud ? w[at++] : command);
        set_position(b, w[at++]);
        if (!too_large(a, b) && !(fine && fine_line(s, a, b)))
            backend->line(s, a, b);
        a = b;
    }
}

void rectangle(const uint32_t *w)
{
    uint32_t command = w[0];
    bool textured = command >> 26 & 1;
    GpuStyle s = style_now();
    s.textured = textured;
    s.raw_texture = textured && (command >> 24 & 1);
    s.semi = command >> 25 & 1;
    GpuVertex corner = {};
    set_colour(corner, command);
    set_position(corner, w[1]);
    int at = 2;
    if (textured) {
        corner.u = (uint8_t)w[at];
        corner.v = (uint8_t)(w[at] >> 8);
        set_clut(s, w[at]);
        at++;
    }
    int width, height;
    switch (command >> 27 & 3) {
    case 1: width = height = 1; break;
    case 2: width = height = 8; break;
    case 3: width = height = 16; break;
    default:
        width = (int)(w[at] & 0x3FF);
        height = (int)(w[at] >> 16 & 0x1FF);
    }
    if (width == 0 || height == 0)
        return;
    s.sharp = is_sharp(s);
    if (!textured && !s.semi)
        mark_loaded(std::max<int>(corner.x, s.clip_x0), std::max<int>(corner.y, s.clip_y0), std::min(corner.x + width, s.clip_x1 + 1) - std::max<int>(corner.x, s.clip_x0),
                    std::min(corner.y + height, s.clip_y1 + 1) - std::max<int>(corner.y, s.clip_y0), false);
    bool flip_x = textured && (env[E1] >> 12 & 1), flip_y = textured && (env[E1] >> 13 & 1);
    if (textured && extras.soft_flat && !racing && !flip_x && !flip_y && corner.u + width <= 256 && corner.v + height <= 256) {
        s.flat = true;
        GpuVertex v[4] = {corner, corner, corner, corner};
        for (int i = 0; i < 4; i++) {
            const int right = i & 1 ? width : 0, down = i >> 1 ? height : 0, u = corner.u + right, t = corner.v + down;
            v[i].x = (int16_t)(corner.x + right), v[i].y = (int16_t)(corner.y + down);
            v[i].u = (uint8_t)std::min(u, 255), v[i].v = (uint8_t)std::min(t, 255);
            v[i].exact = {(float)v[i].x, (float)v[i].y, 65536, (int16_t)((u - v[i].u) * 256 - 128), (int16_t)((t - v[i].v) * 256 - 128)};
        }
        return backend->quad(s, v);
    }
    if (!flip_x && !flip_y)
        return backend->rect(s, corner, width, height);
    // A flipped rectangle: the backend only counts u and v upwards, so it gets one column, row or pixel at a time.
    int step_x = flip_x ? 1 : width, step_y = flip_y ? 1 : height;
    for (int y = 0; y < height; y += step_y)
        for (int x = 0; x < width; x += step_x) {
            GpuVertex piece = corner;
            piece.x = (int16_t)(corner.x + x);
            piece.y = (int16_t)(corner.y + y);
            piece.u = (uint8_t)(flip_x ? corner.u - x : corner.u + x);
            piece.v = (uint8_t)(flip_y ? corner.v - y : corner.v + y);
            backend->rect(s, piece, step_x, step_y);
        }
}

// The size of a transfer or a copy: 0 means the whole of VRAM in that direction.
void transfer_size(uint32_t word, int &w, int &h)
{
    w = (int)(((word & 0xFFFF) - 1) & 0x3FF) + 1;
    h = (int)(((word >> 16) - 1) & 0x1FF) + 1;
}

// One row of an upload or a copy under the mask setting. The backend's upload and copy know nothing of it, so it is applied here.
void masked_row(int x, int y, int w, const uint16_t *source)
{
    uint16_t row[1024];
    backend->read(x, y, w, 1, row);
    for (int i = 0; i < w; i++)
        if (!(env[E6] & 2) || !(row[i] & 0x8000))
            row[i] = (uint16_t)(source[i] | (env[E6] & 1 ? 0x8000 : 0));
    backend->upload(x, y, w, 1, row);
}

void remember(int x, int y, int w, int h, const uint16_t *pixels)
{
    for (int row = 0; row < h; row++)
        for (int i = 0; i < w; i++)
            memory[(y + row) & 511][(x + i) & 1023] = pixels[(size_t)row * w + i];
    memory_round++;
}

void upload(const uint32_t *words)
{
    int x = (int)(words[1] & 0x3FF), y = (int)(words[1] >> 16 & 0x1FF), w, h;
    transfer_size(words[2], w, h);
    static std::vector<uint16_t> pixels;
    pixels.resize((size_t)w * h);
    memcpy(pixels.data(), words + 3, pixels.size() * 2);        // the first pixel is in the low half of a word
    remember(x, y, w, h, pixels.data());
    if (!racing)
        mark_loaded(x, y, w, h, true);
    if (!(env[E6] & 3))
        return backend->upload(x, y, w, h, pixels.data());
    for (int row = 0; row < h; row++)
        masked_row(x, (y + row) & 511, w, &pixels[(size_t)row * w]);
}

void copy(const uint32_t *words)
{
    int from_x = (int)(words[1] & 0x3FF), from_y = (int)(words[1] >> 16 & 0x1FF);
    int x = (int)(words[2] & 0x3FF), y = (int)(words[2] >> 16 & 0x1FF), w, h;
    transfer_size(words[3], w, h);
    for (int row = 0; row < h; row++) {
        uint16_t moved[1024];
        for (int i = 0; i < w; i++)
            moved[i] = memory[(from_y + row) & 511][(from_x + i) & 1023];
        remember(x, y + row, w, 1, moved);
    }
    if (!(env[E6] & 3))
        return backend->copy(from_x, from_y, x, y, w, h);
    uint16_t source[1024];
    for (int row = 0; row < h; row++) {
        backend->read(from_x, (from_y + row) & 511, w, 1, source);
        masked_row(x, (y + row) & 511, w, source);
    }
}

void fill(const uint32_t *words)
{
    uint32_t c = words[0];
    uint16_t colour = (uint16_t)((c >> 3 & 31) | (c >> 11 & 31) << 5 | (c >> 19 & 31) << 10);
    int x = (int)(words[1] & 0x3F0), y = (int)(words[1] >> 16 & 0x1FF);
    int w = (int)(((words[2] & 0x3FF) + 15) & ~15u), h = (int)(words[2] >> 16 & 0x1FF);
    if (w && h)
        mark_loaded(x, y, w, h, false), backend->fill(x, y, w, h, colour);
}

// Runs the command at w if all of it is among the n words; gives the number of words it took, or 0.
size_t run_one(const uint32_t *w, size_t n, const Exact *exact)
{
    uint32_t command = w[0], op = command >> 24;
    size_t length = 1;
    switch (command >> 29) {
    case 0:
        if (op == 0x02) {
            if (n < 3)
                return 0;
            fill(w);
            return 3;
        }
        if (op == 0x00 || op == 0x01 || op == 0x1F)     // nothing, the texture cache, the interrupt
            return 1;
        break;
    case 1: {
        size_t count = command >> 27 & 1 ? 4 : 3;
        length = 1 + count * (1 + (command >> 26 & 1)) + (command >> 28 & 1 ? count - 1 : 0);
        if (n < length)
            return 0;
        polygon(w, exact);
        return length;
    }
    case 2:
        length = line_length(w, n);
        if (!length || n < length)
            return 0;
        lines(w, length);
        return length;
    case 3:
        length = 2 + (command >> 26 & 1) + ((command >> 27 & 3) == 0);
        if (n < length)
            return 0;
        rectangle(w);
        return length;
    case 4:
        if (n < 4)
            return 0;
        copy(w);
        return 4;
    case 5: {
        if (n < 3)
            return 0;
        int width, height;
        transfer_size(w[2], width, height);
        length = 3 + ((size_t)width * height + 1) / 2;
        if (n < length)
            return 0;
        upload(w);
        return length;
    }
    case 6:
        psx_fatal(nullptr, "GPU: a read of VRAM (%08X) among the commands; reads go to the backend directly", command);
    case 7:
        switch (op) {
        case 0xE1: env[E1] = command & 0x3FFF; return 1;
        case 0xE2: env[E2] = command & 0xFFFFF; return 1;
        case 0xE3: env[E3] = command & 0xFFFFF; return 1;
        case 0xE4: env[E4] = command & 0xFFFFF; return 1;
        case 0xE5: env[E5] = command & 0x3FFFFF; return 1;
        case 0xE6: env[E6] = command & 3; return 1;
        }
        break;
    }
    psx_fatal(nullptr, "GPU: unknown command %08X", command);
}

// The words of a list's node. A link has 24 bits: 800000h-8003FFh is what is left of a scratchpad address.
const uint8_t *list_host(uint32_t address)
{
    if ((address & 0xFFFFFF) - 0x800000 < 0x400 && !(address & 0x1F000000))
        address |= 0x1F000000;
    return psx_host(address & ~3u);
}
}

// Whether polygons are to know how deep they lie
static bool wants_depth() { return use_exact || fast || extras.haze || extras.soft_lights; }

// A wide picture needs the points too: by them the world is told from what is flat.
static void points_wanted()
{
    static bool used = false;
    const bool wanted = wants_depth() || wide < 1;
    if (wanted && !gte_points && used)
        memset(static_cast<void *>(g_points), 0, sizeof g_points);         // those of long ago
    used |= wanted;
    gte_points = wanted;
}

void gpu_init(GpuBackend *b)
{
    backend = b;
    memset(env, 0, sizeof env);
    pending.clear();
    pictures.clear();
    points_wanted();
}

GpuBackend *gpu_backend() { return backend; }

void gpu_exact(bool on)
{
    use_exact = on;
    gte_fine = use_exact || fast;
    points_wanted();
}
void gpu_fast(bool on)
{
    fast = on;
    gte_fine = use_exact || fast;
    points_wanted();
}
void gpu_keep(bool on, float more, float near_more)
{
    keeping = on;
    wider = on ? more : 1, nearby = on ? near_more : 0;
    gpu_wide_view();
}
void gpu_extras(const GpuExtras &e)
{
    extras = e;
    points_wanted();
}
void gpu_haze_depth(float depth) { haze.depth = depth; }
void gpu_load_memory(const uint16_t *vram) { memcpy(memory, vram, sizeof memory), memory_round++; }
void (*gpu_listener)(const uint32_t *words, int count, const Exact *exact);

void gpu_gp0(const uint32_t *words, int count, const Exact *exact)
{
    if (count <= 0)
        return;
    if (gpu_listener)
        gpu_listener(words, count, exact);
    if (!wants_depth())
        exact = nullptr;
    size_t n = (size_t)count;
    bool kept = !pending.empty();
    if (kept) {
        pending.insert(pending.end(), words, words + n);
        words = pending.data();
        n = pending.size();
        exact = nullptr;                // a command in two parts is rare: it is drawn as the PS1 does
    }
    size_t at = 0;
    while (at < n) {
        size_t used = run_one(words + at, n - at, exact ? exact + at : nullptr);
        if (!used)
            break;
        at += used;
    }
    if (kept)
        pending.erase(pending.begin(), pending.begin() + at);
    else
        pending.assign(words + at, words + n);
}

// ---- the wide picture ------------------------------------------------------------
namespace {
struct Box { int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20); };      // inclusive

// Finds out where commands would draw.
struct Measure : GpuBackend {
    Box box;
    void add(const GpuStyle &s, int x0, int y0, int x1, int y1)
    {
        x0 = std::max<int>(x0, s.clip_x0), y0 = std::max<int>(y0, s.clip_y0), x1 = std::min<int>(x1, s.clip_x1), y1 = std::min<int>(y1, s.clip_y1);
        if (x0 <= x1 && y0 <= y1)
            box = {std::min(box.x0, x0), std::min(box.y0, y0), std::max(box.x1, x1), std::max(box.y1, y1)};
    }
    void triangle(const GpuStyle &s, const GpuVertex v[3]) override
    {
        add(s, std::min({v[0].x, v[1].x, v[2].x}), std::min({v[0].y, v[1].y, v[2].y}), std::max({v[0].x, v[1].x, v[2].x}) - 1,
            std::max({v[0].y, v[1].y, v[2].y}) - 1);
    }
    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override { add(s, c.x, c.y, c.x + w - 1, c.y + h - 1); }
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override
    {
        add(s, std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
    }
    void fill(int, int, int, int, uint16_t) override {}
    void upload(int, int, int, int, const uint16_t *) override {}
    void copy(int, int, int, int, int, int) override {}
    void read(int, int, int w, int h, uint16_t *pixels) override { std::fill(pixels, pixels + w * h, uint16_t(0)); }
    void present(const GpuDisplay &) override {}
};

struct Packet {
    size_t at;                      // in the words of the list
    int count;
    Box box;
    int group;
};

// What of a flat list belongs together: parts of it not more than this apart, in the PS1's pixels.
constexpr int APART = 9;
bool together(const Box &a, const Box &b, int apart = APART)
{
    return a.x0 - b.x1 <= apart && b.x0 - a.x1 <= apart && a.y0 - b.y1 <= apart && b.y0 - a.y1 <= apart;
}
void join(std::vector<Box> &groups, Box all)
{
    for (size_t i = 0; i < groups.size(); i++)           // it may join several, and those then reach others
        if (groups[i].x0 <= groups[i].x1 && together(all, groups[i])) {
            all = {std::min(all.x0, groups[i].x0), std::min(all.y0, groups[i].y0), std::max(all.x1, groups[i].x1), std::max(all.y1, groups[i].y1)};
            groups[i] = Box();
            i = (size_t)-1;
        }
    groups.push_back(all);
}
bool within(const Box &a, const Box &b) { return a.x0 <= a.x1 && b.x0 <= a.x0 && b.x1 >= a.x1 && b.y0 <= a.y0 && b.y1 >= a.y1; }

void run(const uint32_t *words, int count)
{
    for (int at = 0; at < count;) {
        size_t used = run_one(words + at, (size_t)(count - at), nullptr);
        if (!used)
            break;
        at += (int)used;
    }
}

// 0 for the left third of the picture, 1 for the middle one, 2 for the right one
int third_of(const Picture &p, int a, int b)
{
    const float w = (float)(p.x1 - p.x0 + 1), x = (float)(a + b + 1) / 2 - (float)p.x0;
    return x < w / 3 ? 0 : x > w * 2 / 3 ? 2 : 1;
}
// what does not move when something between a and b is drawn squeezed: that edge, or the middle
float still_at(const Picture &p, int a, int b) { return (float)p.x0 + (float)(p.x1 - p.x0 + 1) / 2 * (float)third_of(p, a, b); }

// The instruments and messages over a wide picture. A group in the left third keeps its distance to the left edge, one in the right third
// to the right edge, the others to the middle. What goes from edge to edge, as a shade over all, stays as it is.
void flat_list(const std::vector<uint32_t> &words, std::vector<Packet> &packets, const Picture &picture)
{
    uint32_t before[6];
    memcpy(before, env, sizeof env);
    GpuBackend *real = backend;
    std::vector<Box> groups;
    // the mirror's frame goes where the mirror is, whatever is beside it
    const Box mirror = {picture.mirror_x0, picture.mirror_y0, picture.mirror_x1, picture.mirror_y1};
    const Box round = {mirror.x0 - APART, mirror.y0 - APART, mirror.x1 + APART, mirror.y1 + APART};
    const auto frames = [&](const Box &b) { return mirror.x0 <= mirror.x1 && within(b, round); };
    for (Packet &p : packets) {
        Measure measure;
        backend = &measure;
        run(&words[p.at], p.count);
        p.box = measure.box;
        p.group = -1;
        if (p.box.x0 > p.box.x1 || p.box.x1 - p.box.x0 >= (picture.x1 - picture.x0) * 9 / 10)
            continue;
        if (!frames(p.box))
            join(groups, p.box);
    }
    backend = real;
    memcpy(env, before, sizeof env);
    const auto third = [&](int a, int b) { return third_of(picture, a, b); };
    for (Packet &p : packets)
        for (size_t i = 0; i < groups.size() && p.group < 0; i++)
            if (within(p.box, groups[i]))
                p.group = (int)i;
    // Instruments of two sides may come so near to each other that they make one group: the time and the speed, once that has three digits.
    // Or what the police say comes right under both. Such a group does not lie in the middle of the picture as a menu or a message does.
    // Then only parts that are nearer to each other belong together, and at last each part goes to its own side.
    std::vector<Packet *> parts;
    for (int apart = APART / 2; apart >= -1; apart = apart > 0 ? apart / 2 : apart - 1)
        for (size_t i = 0, n = groups.size(); i < n; i++) {
            const Box g = groups[i];
            if (g.x0 > g.x1 || third(g.x0, g.x0) == third(g.x1, g.x1) || std::abs(g.x0 + g.x1 + 1 - picture.x0 - picture.x1 - 1) <= 24)
                continue;
            groups[i] = Box();
            parts.clear();
            for (Packet &p : packets)
                if (p.group == (int)i)
                    parts.push_back(&p), p.group = -1;
            for (size_t first = 0; first < parts.size(); first++) {
                if (parts[first]->group >= 0)
                    continue;
                const int group = parts[first]->group = (int)groups.size();
                Box all = parts[first]->box;
                for (bool more = apart >= 0; more;) {
                    more = false;
                    for (Packet *p : parts)
                        for (size_t k = first; p->group < 0 && k < parts.size(); k++)
                            if (parts[k]->group == group && together(p->box, parts[k]->box, apart)) {
                                p->group = group, more = true;
                                all = {std::min(all.x0, p->box.x0), std::min(all.y0, p->box.y0), std::max(all.x1, p->box.x1), std::max(all.y1, p->box.y1)};
                            }
                }
                groups.push_back(all);
            }
        }
    for (const Packet &p : packets) {
        float width = 1, still = 0;
        if (p.group >= 0)
            width = picture.width, still = still_at(picture, groups[(size_t)p.group].x0, groups[(size_t)p.group].x1);
        if (frames(p.box))
            width = picture.width, still = still_at(picture, mirror.x0, mirror.x1);
        if (p.box.x1 - p.box.x0 >= (picture.x1 - picture.x0) * 9 / 10)
            width = 1, still = 0;
        backend->squeeze(width, still);
        gpu_gp0(&words[p.at], p.count);
    }
    backend->squeeze(1, 0);
}

Picture *picture_at(int x, int y)
{
    for (Picture &p : pictures)
        if (x >= p.x0 && x <= p.x1 && y >= p.y0 && y <= p.y1)
            return &p;
    return nullptr;
}
}

void gpu_wide(float width)
{
    wide = std::min(std::max(width, 0.25f), 1.0f);         // the window may change in the middle of a view: the GTE learns of it at the next
    points_wanted();
}
void gpu_wide_view(bool mirror) { gte_width = racing && !mirror ? (int)lroundf(wide / wider * 4096) : 4096; }
void gpu_wide_race(bool on)
{
    racing = on;
    memset(loaded, 0, sizeof loaded);
    if (on && backend)
        backend->race();
    haze.known = false, haze.hills = haze.dome = {};
    gpu_wide_view();
}
bool gpu_is_photo(const GpuDisplay &d)
{
    if (racing || d.rgb24)
        return false;
    int all = 0, of = 0;
    for (int j = std::max(d.y, 0) / 16; j < 32 && j * 16 < d.y + d.h; j++)
        for (int i = std::max(d.x, 0) / 32; i < 32 && i * 32 < d.x + d.w; i++)
            all++, of += loaded[j] >> i & 1;
    return of * 2 > all;
}
float gpu_picture_width(const GpuDisplay &d)
{
    for (int quarter : {2, 1, 3})               // two views one above the other may leave a gap in the middle
        if (const Picture *p = picture_at(d.x + d.w / 2, d.y + d.h * quarter / 4))
            return p->width;
    return 1;
}

// Something else than a wide race has been drawn there: what is left of its pictures is no longer one.
static void not_wide(int x0, int y0, int x1, int y1)
{
    if (pictures.empty() || (racing && wide < 1))
        return;
    pictures.erase(std::remove_if(pictures.begin(), pictures.end(), [&](const Picture &p) {
        return p.x0 <= x1 && x0 <= p.x1 && p.y0 <= y1 && y0 <= p.y1;
    }), pictures.end());
}
void gpu_wide_over(int x, int y, int w, int h) { not_wide(x, y, x + w - 1, y + h - 1); }

bool gpu_wide_put(int x, int y, int w, int h, const uint16_t *pixels)
{
    const Picture *p = racing && wide < 1 ? picture_at(x, y) : nullptr;
    if (!p || x + w - 1 > p->x1 || y + h - 1 > p->y1)
        return false;
    GpuStyle s = {};
    s.clip_x0 = (int16_t)p->x0, s.clip_y0 = (int16_t)p->y0, s.clip_x1 = (int16_t)p->x1, s.clip_y1 = (int16_t)p->y1;
    backend->squeeze(p->width, (float)(p->x0 + p->x1 + 1) / 2);
    for (int row = 0; row < h; row++)
        for (int from = 0, to; from < w; from = to) {
            const uint16_t c = pixels[row * w + from];
            for (to = from + 1; to < w && pixels[row * w + to] == c; to++) {}
            GpuVertex corner = {};
            corner.x = (int16_t)(x + from), corner.y = (int16_t)(y + row);
            corner.r = (uint8_t)((c & 31) << 3), corner.g = (uint8_t)((c >> 5 & 31) << 3), corner.b = (uint8_t)((c >> 10 & 31) << 3);
            backend->rect(s, corner, to - from, 1);
        }
    backend->squeeze(1, 0);
    return true;
}

// Where in VRAM a wide world is drawn. The same list goes on with the mirror's world, in a place of its own within the picture. The mirror is an
// instrument like the others: drawn as on the PS1, and squeezed with its frame.
namespace {
struct WidePlace {
    const float width;
    Picture whole = {};
    bool begun = false;
    uint32_t last[2] = {~0u, ~0u};

    explicit WidePlace(float w) : width(w) {}
    void packet(const void *words, int count)       // before each
    {
        uint32_t place[2] = {env[E3], env[E4]};
        for (int i = 0; i < count; i++) {
            uint32_t word;
            memcpy(&word, (const uint8_t *)words + 4 * i, 4);
            if (word >> 24 < 0xE1 || word >> 24 > 0xE6)
                break;
            if (word >> 24 == 0xE3 || word >> 24 == 0xE4)
                place[(word >> 24) - 0xE3] = word & 0xFFFFF;
        }
        if (place[0] == last[0] && place[1] == last[1])
            return;
        last[0] = place[0], last[1] = place[1];
        const int x0 = place[0] & 0x3FF, y0 = place[0] >> 10 & 0x1FF, x1 = place[1] & 0x3FF, y1 = place[1] >> 10 & 0x1FF;
        if (begun && x0 >= whole.x0 && x1 <= whole.x1 && y0 >= whole.y0 && y1 <= whole.y1 && (x1 - x0) * 2 < whole.x1 - whole.x0 && (y1 - y0) * 2 < whole.y1 - whole.y0) {
            backend->squeeze(width, still_at(whole, x0, x1));
            whole.mirror_x0 = x0, whole.mirror_y0 = y0, whole.mirror_x1 = x1, whole.mirror_y1 = y1;
        } else {
            backend->squeeze(1, 0);
            if (!begun || x0 != whole.x0 || y0 != whole.y0 || x1 != whole.x1 || y1 != whole.y1)
                whole = {x0, y0, x1, y1, width};
            begun = true;
        }
    }
    void done()
    {
        backend->squeeze(1, 0);
        pictures.erase(std::remove_if(pictures.begin(), pictures.end(), [&](const Picture &p) {
            return p.x0 <= whole.x1 && whole.x0 <= p.x1 && p.y0 <= whole.y1 && whole.y0 <= p.y1;
        }), pictures.end());
        pictures.push_back(whole);
    }
};
}

// ---- lists word by word ------------------------------------------------------------
// All words of a list are copied out with their points and go through gpu_gp0(). Only the checks do it so, see gpu_lists_check().
// A list while the picture is wide: a world makes its picture a wide one, and what is flat goes over it as flat_list() says.
static void wide_list(uint32_t address)
{
    const float width = wide;
    static std::vector<uint32_t> words;
    static std::vector<Exact> exact;
    static std::vector<Packet> packets;
    words.clear(), exact.clear(), packets.clear();
    bool world = false;
    for (int nodes = 0; address != 0xFFFFFF; nodes++) {
        const uint8_t *host = nodes < 0x100000 ? list_host(address) : nullptr;
        if (!host)
            psx_fatal(nullptr, "GPU: a list at %08X, which is not in memory or never ends", address);
        uint32_t header;
        memcpy(&header, host, 4);
        const int count = (int)(header >> 24);
        if (count)
            packets.push_back({words.size(), count, {}, -1});
        for (int i = 0; i < count; i++) {
            const uint8_t *word = list_host(address + 4 + 4 * i);
            if (!word)
                psx_fatal(nullptr, "GPU: a packet at %08X runs out of memory", address);
            uint32_t value;
            memcpy(&value, word, 4);
            const ScreenPoint &p = g_points[psx_word_index(word)];
            words.push_back(value);
            exact.push_back(p.word == value ? p.exact : Exact{});
            world |= exact.back().z > 0;
        }
        address = header & 0xFFFFFF;
    }
    if (!world)
        if (const Picture *p = picture_at((int)(env[E3] & 0x3FF), (int)(env[E3] >> 10 & 0x1FF)))
            return flat_list(words, packets, *p);
    if (!world) {
        for (const Packet &p : packets)
            gpu_gp0(&words[p.at], p.count, &exact[p.at]);
        return;
    }
    WidePlace where(width);
    for (const Packet &p : packets) {
        where.packet(&words[p.at], p.count);
        gpu_gp0(&words[p.at], p.count, &exact[p.at]);
    }
    where.done();
}

static void list_by_words(uint32_t address)
{
    if (racing && wide < 1)
        return wide_list(address);
    // Most of a list are the depths at which there is nothing, thousands of them: these two are not to be made anew for each.
    static uint32_t words[255];
    static Exact exact[255];
    for (int nodes = 0;; nodes++) {
        if (nodes >= 0x100000)
            psx_fatal(nullptr, "GPU: a list that never ends, at %08X", address);
        const uint8_t *host = list_host(address);
        if (!host)
            psx_fatal(nullptr, "GPU: a list at %08X, which is not in memory", address);
        uint32_t header;
        memcpy(&header, host, 4);
        const int count = (int)(header >> 24);
        for (int i = 0; i < count; i++) {
            const uint8_t *word = list_host(address + 4 + 4 * i);
            if (!word)
                psx_fatal(nullptr, "GPU: a packet at %08X runs out of memory", address);
            memcpy(&words[i], word, 4);
            if (wants_depth()) {
                const ScreenPoint &p = g_points[psx_word_index(word)];
                exact[i] = p.word == words[i] ? p.exact : Exact{};
            }
        }
        if (count)
            gpu_gp0(words, count, wants_depth() ? exact : nullptr);
        address = header & 0xFFFFFF;
        if (address == 0xFFFFFF) {
            const GpuStyle s = style_now();
            return not_wide(s.clip_x0, s.clip_y0, s.clip_x1, s.clip_y1);
        }
    }
}

// ---- lists straight from the memory ------------------------------------------------
// What a race draws are thousands of links with nothing in them and one or two thousand polygons of the world, one like the other. These go from where
// the game has put them to the backend without a copy; all else goes through gpu_gp0().
namespace {
struct Node { const uint8_t *words; int count; };
std::vector<Node> nodes;

// Finds the links that have a packet.
void walk(uint32_t address)
{
    typedef uint32_t Four __attribute__((vector_size(16)));
    nodes.clear();
    for (uint32_t links = 0; address != 0xFFFFFF; links++) {
        const uint8_t *host = links < 0x100000 ? list_host(address) : nullptr;
        if (!host)
            psx_fatal(nullptr, "GPU: a list at %08X, which is not in memory or never ends", address);
        uint32_t header;
        memcpy(&header, host, 4);
        if (header == address - 4) {
            // A depth at which there is nothing leads to the next one, right before it, and there are mostly more of them. No memory begins but at
            // a multiple of 64 KB.
            const uint32_t from = address;
            for (address = header; (address & 0xFFFF) >= 64; address -= 16) {
                Four four;
                memcpy(&four, list_host(address - 12), 16);
                const Four other = four ^ Four{address - 16, address - 12, address - 8, address - 4};
                uint64_t two[2];
                memcpy(two, &other, 16);
                if (two[0] | two[1])
                    break;
            }
            links += (from - address) / 4 - 1;
            continue;
        }
        if (const int count = (int)(header >> 24)) {
            if (!list_host(address + 4 * (uint32_t)count))
                psx_fatal(nullptr, "GPU: a packet at %08X runs out of memory", address);
            nodes.push_back({host + 4, count});
        }
        address = header & 0xFFFFFF;
    }
}

const ScreenPoint *points_of(const Node &n) { return &g_points[psx_word_index(n.words)]; }

// The haze of a depth as set_haze() has it, from a table
struct Thickness {
    static constexpr int PARTS = 2048;
    static constexpr uint8_t CHANGES = 255;         // within this part; no haze is so thick
    float depth = -1, scale = 0;
    uint8_t part[PARTS];
    static uint8_t exactly(float z, float depth)
    {
        const float t = z / depth;
        return (uint8_t)(220 * (1 - std::exp(-2.0f * t * t)));
    }
    void prepare(float d)
    {
        if (d == depth)
            return;
        depth = d, scale = (float)PARTS / (d * 2.5f);
        for (int i = 0; i < PARTS; i++) {
            const uint8_t a = exactly(std::max(((float)i - 0.01f) / scale, 0.0f), d), b = exactly(((float)i + 1.01f) / scale, d);
            part[i] = a == b ? a : CHANGES;
        }
    }
    uint8_t of(float z) const
    {
        const float at = z * scale;
        const uint8_t known = at < (float)PARTS ? part[(int)at] : CHANGES;
        return known != CHANGES ? known : exactly(z, depth);
    }
};

// A textured polygon of the world as polygon() draws it, w and p being its words and their points. False: it is something else, and nothing has
// been done.
template <bool GOURAUD, int COUNT> bool world_polygon(const uint8_t *words, const ScreenPoint *p)
{
    constexpr int STEP = GOURAUD ? 3 : 2;           // from one corner to the next: colour, place, texture, or without the colour
    uint32_t w[STEP * COUNT + (GOURAUD ? 0 : 1)];
    memcpy(w, words, sizeof w);
    const Exact *exact[COUNT];
    bool before = true;                             // the camera
    for (int i = 0; i < COUNT; i++) {
        const ScreenPoint &q = p[1 + STEP * i];
        if (q.word != w[1 + STEP * i])
            return false;
        exact[i] = &q.exact;
        before &= q.exact.z > 0;
    }
    bool moves = keeping && exact[0]->owner;
    for (int i = 1; moves && i < COUNT; i++)
        moves = exact[i]->owner == exact[0]->owner;
    for (int i = 0; !before && i < COUNT; i++)
        if (!moves || !(exact[i]->z != 0))
            return false;
    if (exact[0]->z >= SKY_FAR || (!use_exact && !moves))
        return false;

    uint16_t face = 0;
    for (int i = 0; i < COUNT; i++)
        face |= exact[i]->spare;
    if ((face & FACE_AWAY) && !moves)
        return false;                               // polygon() leaves it out

    env[E1] = (env[E1] & ~0x9FFu) | (w[2 + STEP] >> 16 & 0x9FF);
    // the style of the one before, if nothing has changed that it comes from
    static struct { uint32_t env[6], command, clut; bool known; GpuStyle s; } like;
    const uint32_t command = w[0] >> 24, clut = w[2] >> 16;
    if (!like.known || like.command != command || like.clut != clut || memcmp(like.env, env, sizeof env)) {
        memcpy(like.env, env, sizeof env), like.command = command, like.clut = clut, like.known = true;
        like.s = style_now();
        like.s.textured = true;
        like.s.raw_texture = command & 1;
        like.s.dither = (env[E1] >> 9 & 1) && !like.s.raw_texture;
        like.s.to_x = (int16_t)sext11(env[E5]), like.s.to_y = (int16_t)sext11(env[E5] >> 11);
        set_clut(like.s, w[2]);
    }
    GpuStyle s = like.s;
    Exact place[COUNT];
    for (int i = 0; i < COUNT; i++)
        place[i] = {exact[i]->x + (float)s.to_x, exact[i]->y + (float)s.to_y, exact[i]->z, exact[i]->u, exact[i]->v, exact[i]->owner, face};
    if (racing && extras.haze && (haze.hills.count || haze.dome.count))
        mix_haze();
    if (before && beside(s, place, COUNT, moves))
        return true;
    GpuVertex v[COUNT];
    for (int i = 0; i < COUNT; i++) {
        const uint32_t at = w[1 + STEP * i], uv = w[2 + STEP * i];
        v[i] = {(int16_t)(sext11(at) + s.to_x), (int16_t)(sext11(at >> 16) + s.to_y), 0, 0, 0, (uint8_t)uv, (uint8_t)(uv >> 8), place[i], 0};
        set_colour(v[i], w[GOURAUD ? STEP * i : 0]);
    }
    if (racing && extras.haze && haze.known) {
        static Thickness thickness;
        thickness.prepare(std::clamp(haze.depth, THIN_AT, THICK_AT));
        for (int k = 0; k < 3; k++)
            s.haze[k] = (uint8_t)haze.colour[k];
        for (int i = 0; i < COUNT; i++)
            v[i].haze = thickness.of(std::max(place[i].z, 0.0f));
    }
    s.whole = moves && !use_exact;
    s.holes = extras.soft_holes && use_exact && has_holes_known(s);
    draw(s, v, COUNT, moves);
    return true;
}

void packet(const Node &n)
{
    const ScreenPoint *p = points_of(n);
    const bool deep = wants_depth();
    if (deep && !gpu_listener && pending.empty() && (racing || !extras.soft_flat)) {
        const uint32_t op = n.words[3] & 0xFE;          // the lowest bit: the texture as it is. Semi-transparent ones are not among these
        if (op == 0x3C ? n.count == 12 && world_polygon<true, 4>(n.words, p) : op == 0x2C ? n.count == 9 && world_polygon<false, 4>(n.words, p) :
            op == 0x34 ? n.count == 9 && world_polygon<true, 3>(n.words, p) : op == 0x24 ? n.count == 7 && world_polygon<false, 3>(n.words, p) : false)
            return;
    }
    static uint32_t words[255];
    static Exact exact[255];
    memcpy(words, n.words, 4 * (size_t)n.count);
    for (int i = 0; deep && i < n.count; i++)
        exact[i] = p[i].word == words[i] ? p[i].exact : Exact{};
    gpu_gp0(words, n.count, deep ? exact : nullptr);
}

// The packets of a list lie all over the memory: one that comes soon is asked for now.
void ask_for(size_t k)
{
    if (k >= nodes.size())
        return;
    const ScreenPoint *p = points_of(nodes[k]);
    __builtin_prefetch(nodes[k].words), __builtin_prefetch(nodes[k].words + 47);
    for (int i : {1, 4, 7, 10})
        __builtin_prefetch(p + i);
}

void list_straight(uint32_t address)
{
    constexpr size_t SOON = 6;
    walk(address);
    if (!racing || wide >= 1) {
        for (size_t k = 0; k < nodes.size(); k++)
            ask_for(k + SOON), packet(nodes[k]);
        const GpuStyle s = style_now();
        return not_wide(s.clip_x0, s.clip_y0, s.clip_x1, s.clip_y1);
    }
    bool world = false;
    for (size_t k = 0; k < nodes.size() && !world; k++)
        for (int i = 0; i < nodes[k].count && !world; i++) {
            const ScreenPoint &p = points_of(nodes[k])[i];
            world = p.exact.z > 0 && !memcmp(&p.word, nodes[k].words + 4 * i, 4);
        }
    const Picture *over = world ? nullptr : picture_at((int)(env[E3] & 0x3FF), (int)(env[E3] >> 10 & 0x1FF));
    if (over) {
        static std::vector<uint32_t> words;
        static std::vector<Packet> packets;
        words.clear(), packets.clear();
        for (const Node &n : nodes) {
            packets.push_back({words.size(), n.count, {}, -1});
            words.resize(words.size() + (size_t)n.count);
            memcpy(&words[packets.back().at], n.words, 4 * (size_t)n.count);
        }
        return flat_list(words, packets, *over);
    }
    WidePlace where(wide);
    for (size_t k = 0; k < nodes.size(); k++) {
        ask_for(k + SOON);
        if (world)
            where.packet(nodes[k].words, nodes[k].count);
        packet(nodes[k]);
    }
    if (world)
        where.done();
}

// ---- both, held against each other -------------------------------------------------
int compared = -1;                                  // lists, -1: not asked for

// All that a backend is told, field by field. The same squeeze() once more says nothing.
struct Told : GpuBackend {
    std::vector<uint8_t> all;
    float width = 1, still = 0;
    void bytes(const void *p, size_t size) { all.insert(all.end(), (const uint8_t *)p, (const uint8_t *)p + size); }
    void numbers(std::initializer_list<int> n) { bytes(n.begin(), n.size() * sizeof(int)); }
    void add(const GpuStyle &s)
    {
        numbers({s.textured, s.raw_texture, s.semi, s.dither, s.blend, s.depth, s.page_x, s.page_y, s.clut_x, s.clut_y, s.window_mask_x, s.window_mask_y, s.window_x, s.window_y,
                 s.clip_x0, s.clip_y0, s.clip_x1, s.clip_y1, s.set_mask, s.check_mask, s.sharp, s.holes, s.haze[0], s.haze[1], s.haze[2], s.sky, s.whole, s.to_x, s.to_y, s.flat, s.glow});
        bytes(&width, 4), bytes(&still, 4);
    }
    void add(const GpuVertex &v) { numbers({v.x, v.y, v.r, v.g, v.b, v.u, v.v, v.haze}), bytes(&v.exact, sizeof v.exact); }
    void triangle(const GpuStyle &s, const GpuVertex v[3]) override { numbers({1}), add(s), add(v[0]), add(v[1]), add(v[2]); }
    void quad(const GpuStyle &s, const GpuVertex v[4]) override { numbers({2}), add(s), add(v[0]), add(v[1]), add(v[2]), add(v[3]); }
    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override { numbers({3, w, h}), add(s), add(c); }
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override { numbers({4}), add(s), add(a), add(b); }
    void fill(int x, int y, int w, int h, uint16_t c) override { numbers({5, x, y, w, h, c}); }
    void upload(int x, int y, int w, int h, const uint16_t *p) override { numbers({6, x, y, w, h}), bytes(p, (size_t)w * h * 2); }
    void copy(int fx, int fy, int x, int y, int w, int h) override { numbers({7, fx, fy, x, y, w, h}); }
    void read(int x, int y, int w, int h, uint16_t *p) override { numbers({8, x, y, w, h}), std::fill(p, p + w * h, uint16_t(0)); }
    void squeeze(float w, float at) override { width = w, still = at; }
    void present(const GpuDisplay &) override {}
};
// All that a list may change here
struct Before {
    uint32_t e[6], l[32], round;
    Haze h;
    std::vector<uint32_t> waiting;
    std::vector<Picture> wides;
    std::vector<uint8_t> vram;
    void take()
    {
        memcpy(e, env, sizeof e), memcpy(l, loaded, sizeof l), h = haze, waiting = pending, wides = pictures, round = memory_round;
        vram.assign((const uint8_t *)memory, (const uint8_t *)memory + sizeof memory);
    }
    void put_back() const
    {
        memcpy(env, e, sizeof e), memcpy(loaded, l, sizeof l), haze = h, pending = waiting, pictures = wides;
        memcpy(memory, vram.data(), sizeof memory), memory_round = round;       // from here on the same is loaded in the same order
    }
    bool operator==(const Before &o) const
    {
        return !memcmp(e, o.e, sizeof e) && !memcmp(l, o.l, sizeof l) && !memcmp(&h, &o.h, sizeof h) && waiting == o.waiting && vram == o.vram &&
               wides.size() == o.wides.size() && (wides.empty() || !memcmp(wides.data(), o.wides.data(), wides.size() * sizeof(Picture)));
    }
};

void compare_list(uint32_t address)
{
    static Before start, after[2];
    static Told told[2];
    GpuBackend *const real = backend;
    const auto listener = gpu_listener;
    gpu_listener = nullptr;
    start.take();
    for (int way = 0; way < 2; way++) {
        told[way].all.clear(), told[way].squeeze(1, 0);
        backend = &told[way];
        way ? list_straight(address) : list_by_words(address);
        after[way].take(), start.put_back();
    }
    backend = real, gpu_listener = listener;
    if (told[0].all != told[1].all)
        psx_fatal(nullptr, "GPU: list %d after %d polygons is drawn in another way than word by word (%zu bytes, not %zu)", compared, (int)nodes.size(), told[1].all.size(), told[0].all.size());
    if (!(after[0] == after[1]))
        psx_fatal(nullptr, "GPU: list %d leaves another state than word by word", compared);
    compared++;
}
}

int gpu_lists_check(bool on)
{
    const int count = std::max(compared, 0);
    compared = on ? 0 : -1;
    return count;
}

void gpu_list(uint32_t address)
{
    if (compared >= 0)
        compare_list(address);
    g_gpu_by_words ? list_by_words(address) : list_straight(address);
}

void gpu_save_state(void *to96bytes)
{
    memset(to96bytes, 0, 96);
    memcpy(to96bytes, env, sizeof env);
}

void gpu_load_state(const void *from96bytes)
{
    memcpy(env, from96bytes, sizeof env);
    pending.clear();
}
