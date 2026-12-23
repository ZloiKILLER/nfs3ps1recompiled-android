// The GPU backend on OpenGL ES 3.0. VRAM is there twice:
//  - the picture side: RGBA8, 1024*scale x 512*scale, everything that was drawn. A 5-bit part c is stored as c*8, bit 15 in alpha.
//  - the texture side: 1024x512 R16UI, the raw words, for texelFetch. What the GPU has drawn is not there yet; "dirty" blocks say where,
//    and they are converted before anything looks at them.
// Row 0 of either texture (and of the framebuffers) is line 0 of VRAM, so nothing is turned over except on the way to the window.
//
// Coverage does not rely on GL's rasterisation rules, which leave samples on an edge to the implementation. The geometry is only a cover
// that is a little too big; the fragment shader decides with integer edge functions and the PS1's top-left rule, and interpolates colour
// and texture coordinates from the same integers, rounded to the nearest as the software backend does. Pixel i of the picture stands for
// the PS1 position i/scale, so at scale 1 the samples are the PS1's integer positions, and at any scale a rectangle covers exactly the
// pixels that fill() and upload() write for it.
//
// A triangle with exact points (gpu_exact() in gpu.h) is an ordinary one for GL: it decides the coverage, and it interpolates with the depth.
//
// Kept away from, as the lists of driver faults in Dolphin, PPSSPP and Chromium have them: buffers written while the chip reads them (Mali waits
// for them all the same), tables in shaders, & of whole vectors (Mali), "!" of a bool (Adreno), and targets changed in the middle of a picture.
#include <GLES3/gl3.h>

#include <cstddef>
#include <cstring>
#include <string>

#include "gles_common.h"

int g_highest_scale = MAX_SCALE;
bool g_snapshot_fits = true, g_few_bits = false;
static bool g_merge = true;

namespace {

constexpr int BLOCK = 64, BLOCKS_Y = VRAM_H / BLOCK;     // a row of blocks is 16: a bit each
constexpr size_t MOST_VERTICES = 60000;

enum : uint8_t { F_TEXTURED = 1, F_RAW = 2, F_SEMI = 4, F_DITHER = 8, F_SET_MASK = 16, F_RECT = 32, F_EXACT = 64, F_FLAT = 128 };
enum : uint8_t { M_SHARP = 4, M_HOLES = 8 };        // beside the depth

struct Vertex {
    float pos[3];               // of the cover, in pixels of the picture, and 1; of an exact triangle: its own point and w
    int16_t p01[4];             // x0 y0 x1 y1 in VRAM pixels; of a rectangle: the corner and the corner past the end
                                // an exact triangle has here, for each vertex: nothing in x2, y2, c1 and c2, the vertex's own colour in c0,
                                // texel in u0 v0 and what is to be added to it in x0 y0, in 256ths, the least u v of the three in u1 v1 and the greatest in u2 v2
    int16_t p2clut[4];          // x2 y2, then the CLUT's corner
    uint8_t c0[4], c1[4], c2[4];    // the colours; the fourth bytes are flags, depth and MORE, blend mode
    uint8_t uv01[4];            // u0 v0 u1 v1
    uint8_t uv2page[4];         // u2 v2, page_x / 64, page_y / 256
    uint8_t window[4];          // mask x, mask y, offset x, offset y
    uint8_t haze[4];            // of the three; an exact triangle has the vertex's own in the first
};
static_assert(sizeof(Vertex) == 56, "the attributes are set up for this layout");

struct State {
    Kind kind = OPAQUE;
    bool mask_pass = false;     // semi-transparent with "set mask": alpha is written by a pass of its own
    bool check = false;         // draw only where the snapshot's bit 15 is clear
    Box clip = {0, 0, VRAM_W, VRAM_H};
    float width = 1, still = 0; // squeeze()
    uint32_t haze = 0;          // haze_of()
    bool like(const State &o) const     // but for the kind and the haze
    {
        return mask_pass == o.mask_pass && check == o.check && clip.x0 == o.clip.x0 && clip.y0 == o.clip.y0 &&
               clip.x1 == o.clip.x1 && clip.y1 == o.clip.y1 && width == o.width && still == o.still;
    }
};

struct Batch {
    State state;
    size_t first, count;
};

// ---- shaders -------------------------------------------------------------------

// The two for drawing get the version before them, and FULL, SOFT, EDGES, HAZE, SHARP and HOLES for what GpuBetter has on. Without these it is the PS1's own
// arithmetic, whole numbers all the way.
const char *const DRAW_VS = R"(
#ifdef EDGES                // a pixel of which the triangle has only a part is not asked in its middle, which may be outside
#define ACROSS centroid
#else
#define ACROSS
#endif
precision highp float;
precision highp int;
layout(location = 0) in vec3 a_pos;
layout(location = 1) in ivec4 a_p01;
layout(location = 2) in ivec4 a_p2clut;
layout(location = 3) in uvec4 a_c0;
layout(location = 4) in uvec4 a_c1;
layout(location = 5) in uvec4 a_c2;
layout(location = 6) in uvec4 a_uv01;
layout(location = 7) in uvec4 a_uv2page;
layout(location = 8) in uvec4 a_window;
#ifdef HAZE
layout(location = 9) in uvec4 a_haze;
flat out uvec4 v_hazes;
ACROSS out float v_haze;    // of exact triangles
#endif
uniform vec2 u_size;
uniform vec2 u_squeeze;     // the width, and what it leaves on the left, in pixels of the picture
flat out ivec4 v_p01;
flat out ivec4 v_p2clut;
flat out uvec4 v_c0;
flat out uvec4 v_c1;
flat out uvec4 v_c2;
flat out uvec4 v_uv01;
flat out uvec4 v_uv2page;
flat out uvec4 v_window;
ACROSS out vec3 v_colour;   // of exact triangles
ACROSS out vec2 v_uv;
void main()
{
    v_p01 = a_p01;
    v_p2clut = a_p2clut;
    v_c0 = a_c0;
    v_c1 = a_c1;
    v_c2 = a_c2;
    v_uv01 = a_uv01;
    v_uv2page = a_uv2page;
    v_window = a_window;
#ifdef HAZE
    v_hazes = a_haze;
    v_haze = float(a_haze.x);
#endif
    v_colour = vec3(a_c0.rgb);
    v_uv = vec2(a_uv01.xy) + ((a_c0.a & 64u) != 0u ? vec2(a_p01.xy) / 256.0 : vec2(0.0));
    vec2 at = vec2(a_pos.x * u_squeeze.x + u_squeeze.y, a_pos.y);
    gl_Position = vec4((at / u_size * 2.0 - 1.0) * a_pos.z, 0.0, a_pos.z);
}
)";

const char *const DRAW_FS = R"(
#ifdef EDGES
#define ACROSS centroid
#else
#define ACROSS
#endif
#if defined(FULL) || defined(SOFT) || defined(HAZE) || defined(SHARP) || defined(HOLES)
#define FRACTIONS
#endif
precision highp float;
precision highp int;
precision highp usampler2D;
precision highp sampler2D;
uniform usampler2D u_raw;
uniform sampler2D u_snapshot;
uniform int u_scale;
uniform int u_pass;         // 0 everything, 1 only what is not semi-transparent, 2 only what is, 3 only bit 15
uniform int u_check;
uniform int u_blend;        // blending is on
uniform vec2 u_squeeze;
flat in ivec4 v_p01;
flat in ivec4 v_p2clut;
flat in uvec4 v_c0;
flat in uvec4 v_c1;
flat in uvec4 v_c2;
flat in uvec4 v_uv01;
flat in uvec4 v_uv2page;
flat in uvec4 v_window;
ACROSS in vec3 v_colour;
ACROSS in vec2 v_uv;
#ifdef HAZE
uniform vec3 u_haze;
flat in uvec4 v_hazes;
ACROSS in float v_haze;
#endif
out vec4 o_colour;

// -4  0 -3  1 / 2 -2  3 -1 / -3  1 -4  0 / 3 -1  2 -2, by the lowest two bits of the place
int dither(ivec2 n)
{
    int x = n.x & 3;
    int y = n.y & 3;
    return ((x ^ y) & 1) * 4 + (y & 1) * 2 + (((x ^ y) >> 1) & 1) - 4;
}

int edge(ivec2 a, ivec2 b, ivec2 p)
{
    return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

// Samples on a left or top edge are in, on the others they are out.
int bias(ivec2 a, ivec2 b)
{
    return b.y < a.y || (b.y == a.y && b.x > a.x) ? 0 : -1;
}

uint word(int x, int y)
{
    return texelFetch(u_raw, ivec2(x & 1023, y & 511), 0).r;
}

uint texel_at(ivec2 uv)
{
    int mask_x = int(v_window.x) * 8;
    int mask_y = int(v_window.y) * 8;
    uv.x = (uv.x & (255 - mask_x)) | ((int(v_window.z) * 8) & mask_x);
    uv.y = (uv.y & (255 - mask_y)) | ((int(v_window.w) * 8) & mask_y);
    int depth = int(v_c1.a & 3u);
    int page_x = int(v_uv2page.z) * 64;
    int y = int(v_uv2page.w) * 256 + uv.y;
    if (depth == 0) {
        uint w = word(page_x + (uv.x >> 2), y);
        int index = int((w >> uint((uv.x & 3) * 4)) & 15u);
        return word(v_p2clut.z + index, v_p2clut.w);
    } else if (depth == 1) {
        uint w = word(page_x + (uv.x >> 1), y);
        int index = int((w >> uint((uv.x & 1) * 8)) & 255u);
        return word(v_p2clut.z + index, v_p2clut.w);
    }
    return word(page_x + uv.x, y);
}

ivec3 parts(uint texel)
{
    return ivec3(int(texel & 31u), int((texel >> 5) & 31u), int((texel >> 10) & 31u));
}

#ifdef SHARP
ivec2 g_least;              // the sprite's own texels
ivec2 g_most;

vec4 near(vec2 i, float none)
{
    ivec2 at = ivec2(i);
    ivec2 inside = clamp(at, g_least, g_most);
    if (none > 0.5 && (inside.x != at.x || inside.y != at.y))
        return vec4(0.0);
    uint texel = texel_at(inside);
    return texel == 0u ? vec4(0.0) : vec4(vec3(parts(texel)) / 31.875, (texel & 0x8000u) != 0u ? 1.0 : 0.5);
}
SHARP_HERE
#endif

#if defined(SOFT) || defined(HOLES)
// Of what is drawn at all: the colour by its share, the share, and that of bit 15
void add(int u, int v, float share, inout vec4 sum, inout float sum15)
{
    uint texel = texel_at(ivec2(u, v));
    if (texel != 0u) {
        sum += vec4(vec3(parts(texel)), 1.0) * share;
        sum15 += float(texel >> 15) * share;
    }
}
#endif

void main()
{
    ivec2 here = ivec2(gl_FragCoord.xy);
    ivec2 p = ivec2(int(floor((gl_FragCoord.x - u_squeeze.y) / u_squeeze.x)), here.y);
    int flags = int(v_c0.a);
    ivec3 colour;
    ivec2 uv;
    int more = int(v_c1.a);
#ifdef HAZE
    float haze = 0.0;
#endif
#ifdef HOLES
    vec2 step_uv = fwidth(v_uv);
#endif
#ifdef SHARP
    vec2 in_texel = vec2(0.5);
    g_least = ivec2(0);
    g_most = ivec2(255);
#endif
    if ((flags & 32) != 0) {
        // the cover of a rectangle is the rectangle
        p = clamp(p, v_p01.xy * u_scale, v_p01.zw * u_scale - 1);
        uv = (ivec2(v_uv01.xy) + (p - v_p01.xy * u_scale) / u_scale);
        uv.x = uv.x & 255;
        uv.y = uv.y & 255;
        colour = ivec3(v_c0.rgb);
#ifdef SHARP
        in_texel = (vec2((p - v_p01.xy * u_scale) % u_scale) + 0.5) / float(u_scale);
        g_least = ivec2(v_uv01.xy);
        g_most = min(g_least + v_p01.zw - v_p01.xy - 1, ivec2(255));
#endif
    } else if ((flags & 64) != 0) {
        colour = clamp(ivec3(floor(v_colour + 0.5)), 0, 255);
        uv = clamp(ivec2(floor(v_uv + 0.5)), ivec2(v_uv01.zw), ivec2(v_uv2page.xy));
#ifdef HAZE
        haze = v_haze;
#endif
    } else {
        ivec2 a = v_p01.xy * u_scale;
        ivec2 b = v_p01.zw * u_scale;
        ivec2 c = v_p2clut.xy * u_scale;
        int w0 = edge(b, c, p);
        int w1 = edge(c, a, p);
        int w2 = edge(a, b, p);
        if (w0 + bias(b, c) < 0 || w1 + bias(c, a) < 0 || w2 + bias(a, b) < 0)
            discard;
        uint area = uint(w0 + w1 + w2);
        uint s0 = uint(w0);
        uint s1 = uint(w1);
        uint s2 = uint(w2);
        // The sums below are 511 times this at the most and have to stay under 2^32. What is beyond is larger than the game's screen is at
        // the highest scale, and there a quarter of the steps is still finer than the colours and the texels.
        if (area > 8405024u) {
            s0 >>= 2u;
            s1 >>= 2u;
            s2 >>= 2u;
            area = s0 + s1 + s2;
        }
        // the exact linear value, rounded to the nearest, halves up
#ifdef HAZE
        haze = float(s0 * v_hazes.x + s1 * v_hazes.y + s2 * v_hazes.z) / float(area);
#endif
        colour = ivec3((2u * (s0 * v_c0.rgb + s1 * v_c1.rgb + s2 * v_c2.rgb) + area) / (2u * area));
        if ((flags & 128) != 0) {
            // A flat picture: u goes with x alone and v with y. Between the PS1's pixels the value may round to a texel the PS1 never comes
            // to: the last row and column would show what lies beside the picture in VRAM. So what is drawn texel for pixel has the texel
            // of the PS1's pixel, and what is stretched has the PS1's last one to the end of its last pixel.
            ivec2 from = v_p01.xy;
            ivec2 uv_from = ivec2(v_uv01.xy);
            bvec2 second = notEqual(v_p01.zw, from);
            ivec2 to = ivec2(second.x ? v_p01.z : v_p2clut.x, second.y ? v_p01.w : v_p2clut.y);
            ivec2 uv_to = ivec2(second.x ? v_uv01.z : v_uv2page.x, second.y ? v_uv01.w : v_uv2page.y);
            ivec2 size = abs(to - from);
            ivec2 steps = (uv_to - uv_from) * sign(to - from);
            ivec2 at = min(p, (max(from, to) - 1) * u_scale);
            if (abs(steps.x) == size.x)
                at.x = p.x / u_scale * u_scale;
            if (abs(steps.y) == size.y)
                at.y = p.y / u_scale * u_scale;
            ivec2 whole = size * u_scale;
            uv = (2 * (uv_from * whole + steps * (at - from * u_scale)) + whole) / (2 * whole);
#ifdef SHARP
            // a texel for each pixel, forwards or backwards; the last one is not drawn
            ivec2 back = ivec2(steps.x < 0 ? 1 : 0, steps.y < 0 ? 1 : 0);
            in_texel = (vec2((p - min(from, to) * u_scale) % u_scale) + 0.5) / float(u_scale);
            in_texel = mix(in_texel, 1.0 - in_texel, vec2(back));
            g_least = min(uv_from, uv_to) + back;
            g_most = max(uv_from, uv_to) - 1 + back;
#endif
        } else {
            uv = ivec2((2u * (s0 * v_uv01.xy + s1 * v_uv01.zw + s2 * v_uv2page.xy) + area) / (2u * area));
        }
    }
    if (u_check != 0 && texelFetch(u_snapshot, here, 0).a > 0.25)
        discard;

    bool semi = (flags & 4) != 0;
    bool semi_pixel = semi;
    uint bit15 = (flags & 16) != 0 ? 1u : 0u;
    ivec3 c5;
    bool shade = true;          // colour is to be dithered and cut to 5 bits
    float drawn = 1.0;          // of the pixel
    float share15 = 0.0;        // of what is drawn, SHARP
    ivec3 value = colour;
#ifdef FRACTIONS
    vec3 tint = vec3(colour);
#ifdef FULL
    if ((flags & 64) != 0)
        tint = clamp(v_colour, 0.0, 255.0);
#endif
    vec3 level = tint;
#endif
    if ((flags & 1) != 0) {
#ifdef FRACTIONS
        vec3 t;
        uint t15;
#ifdef SHARP
        if ((more & 4) != 0) {
            vec2 rest;
            t = sharp_texel(vec2(uv) + in_texel, float(u_scale), rest).rgb * 31.875;
            if (u_blend == 0)
                rest = vec2(step(0.5, rest.x), step(0.5, rest.y));
            if (rest.x <= 0.0)
                discard;
            drawn = rest.x;
            share15 = rest.y;
            t15 = rest.y >= 0.5 ? 1u : 0u;
        } else
#endif
#if defined(SOFT) || defined(HOLES)
#ifdef SOFT
        if ((flags & 64) != 0) {
#else
        if ((more & 8) != 0) {
#endif
            vec2 whole = floor(v_uv);
            vec2 f = v_uv - whole;
            // The polygon's own texels only: beside them in VRAM is something else.
            ivec2 a = clamp(ivec2(whole), ivec2(v_uv01.zw), ivec2(v_uv2page.xy));
            ivec2 b = clamp(ivec2(whole) + 1, ivec2(v_uv01.zw), ivec2(v_uv2page.xy));
            vec4 sum = vec4(0.0);
            float sum15 = 0.0;
            add(a.x, a.y, (1.0 - f.x) * (1.0 - f.y), sum, sum15);
            add(b.x, a.y, f.x * (1.0 - f.y), sum, sum15);
            add(a.x, b.y, (1.0 - f.x) * f.y, sum, sum15);
            add(b.x, b.y, f.x * f.y, sum, sum15);
#ifdef HOLES
            if ((more & 8) != 0) {
                drawn = clamp((sum.a - 0.5) * max(1.0 / max(max(step_uv.x, step_uv.y), 0.001), 1.0) + 0.5, 0.0, 1.0);
                if (u_blend == 0)
                    drawn = step(0.5, drawn);
            } else
#endif
                drawn = step(0.5, sum.a);
            if (drawn <= 0.0)
                discard;
            t = sum.rgb / max(sum.a, 0.0001);
            t15 = sum15 * 2.0 >= sum.a ? 1u : 0u;
#ifndef SOFT
            uint own = texel_at(uv);        // elsewhere the texels are as they are
            if (own != 0u)
                t = vec3(parts(own));
#endif
            share15 = float(t15);
        } else
#endif
        {
            uint texel = texel_at(uv);
            if (texel == 0u)
                discard;
            t = vec3(parts(texel));
            t15 = texel >> 15;
            share15 = float(t15);
        }
        semi_pixel = semi && t15 != 0u;
        bit15 |= t15;
        level = (flags & 2) != 0 ? t * 8.0 : t * tint * 0.0625;
        value = ivec3(floor(level));
#else
        uint texel = texel_at(uv);
        if (texel == 0u)
            discard;
        ivec3 t = parts(texel);
        semi_pixel = semi && (texel & 0x8000u) != 0u;
        bit15 |= texel >> 15;
        if ((flags & 2) != 0) {
            c5 = t;
            shade = false;
        } else {
            value = (t * colour) >> 4;
        }
#endif
    }
#ifdef HAZE
    // what is added or taken away gets less, it does not get the haze's colour
    level = mix(min(level, vec3(255.0)), semi_pixel && v_c2.a != 0u ? vec3(0.0) : u_haze, haze / 255.0);
    value = ivec3(floor(level + (haze > 0.0 ? 0.5 : 0.0)));
#endif
#ifdef FULL
    vec3 whole_colour = min(level, vec3(248.0)) / 255.0;    // 31 * 8 is the PS1's white
    vec3 quarter = whole_colour * 0.25;
#else
    if (shade) {
        if ((flags & 8) != 0)
            value += dither(p / u_scale);
        c5 = clamp(value, 0, 255) >> 3;
    }
    vec3 whole_colour = vec3(c5 * 8) / 255.0;
    vec3 quarter = vec3((c5 >> 2) * 8) / 255.0;             // F cut to 5 bits first, as the hardware does
#endif

    if ((u_pass == 1 && semi_pixel) || (u_pass == 2 && semi_pixel == false))
        discard;
    if (u_pass == 3) {
        o_colour = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
#if defined(SHARP) || defined(HOLES)
    if (u_blend != 0 && u_pass == 0 && (more & 12) != 0) {      // the texels' shares: how much of what is there stays, how much is new
        float share = semi ? share15 : 0.0;
        float kept = share * (v_c2.a == 0u ? 0.5 : 1.0);
        float given = 1.0 - share * (v_c2.a == 0u ? 0.5 : v_c2.a == 3u ? 0.75 : 0.0);
        o_colour = vec4(whole_colour * given * drawn, 1.0 - drawn * (1.0 - kept));
        return;
    }
#endif
    if (semi_pixel) {
        int mode = int(v_c2.a);
        if (mode == 0)          // B/2 + F/2: the factor kept in alpha is a half
            o_colour = vec4(whole_colour * 0.5, 0.5);
        else if (mode == 3)     // B + F/4
            o_colour = vec4(quarter, 1.0);
        else
            o_colour = vec4(whole_colour * drawn, 1.0);
    } else {
        // With blending on, the alpha is the factor of what is there: 0, so that the texel replaces it.
        float alpha = u_blend != 0 ? 0.0 : float(bit15);
        o_colour = vec4(whole_colour, alpha);
    }
}
)";

// A quad over u_rect (x, y, w, h in pixels of the target, whose size is u_size), for the passes between the two sides.
const char *const QUAD_VS = R"(#version 300 es
precision highp float;
precision highp int;
layout(location = 0) in vec2 a_corner;
uniform vec4 u_rect;
uniform vec2 u_size;
void main()
{
    gl_Position = vec4((u_rect.xy + a_corner * u_rect.zw) / u_size * 2.0 - 1.0, 0.0, 1.0);
}
)";

// picture -> texture side
const char *const TO_RAW_FS = R"(#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;
uniform sampler2D u_picture;
uniform int u_scale;
out highp uint o_word;
void main()
{
    uvec4 c = uvec4(texelFetch(u_picture, ivec2(gl_FragCoord.xy) * u_scale, 0) * 255.0 + 0.5);
    o_word = (c.r >> 3) | ((c.g >> 3) << 5) | ((c.b >> 3) << 10) | (c.a > 63u ? 0x8000u : 0u);
}
)";

// texture side -> picture, for uploads
const char *const TO_PICTURE_FS = R"(#version 300 es
precision highp float;
precision highp int;
precision highp usampler2D;
uniform usampler2D u_raw;
uniform int u_scale;
out vec4 o_colour;
void main()
{
    uint w = texelFetch(u_raw, ivec2(gl_FragCoord.xy) / u_scale, 0).r;
    uvec3 c = uvec3(w & 31u, (w >> 5) & 31u, (w >> 10) & 31u);
    o_colour = vec4(vec3(c * 8u) / 255.0, float(w >> 15));
}
)";

const char *const PRESENT_VS = R"(
precision highp float;
layout(location = 0) in vec2 a_corner;
out vec2 v_at;          // 0..1 over the picture, from its top left
#ifdef TELEVISION
uniform vec2 u_share;   // of the waves' texture: the width and the height of the picture
out vec2 v_wave;
#endif
void main()
{
#ifdef TELEVISION
    v_wave = vec2(a_corner.x, 1.0 - a_corner.y) * u_share;
#endif
    v_at = vec2(a_corner.x, 1.0 - a_corner.y);
    gl_Position = vec4(a_corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Sharp bilinear: texels keep their size and only the window's pixel on a border between two is mixed. At whole multiples it is nearest.
const char *const PRESENT_FS = R"(
precision highp float;
precision highp int;
precision highp usampler2D;
precision highp sampler2D;
uniform sampler2D u_picture;
uniform usampler2D u_raw;
uniform ivec4 u_source;     // x, y, w, h: in VRAM, w in pixels of the display
uniform vec2 u_output;      // the size in the window
uniform int u_scale;
uniform int u_rgb24;
in vec2 v_at;
#ifdef TELEVISION
uniform sampler2D u_waves;
uniform float u_shift;      // of red and blue
in vec2 v_wave;
#endif
out vec4 o_colour;

int byte_at(int column, int line)
{
    uint w = texelFetch(u_raw, ivec2((u_source.x + (column >> 1)) & 1023, line & 511), 0).r;
    return int((w >> uint((column & 1) * 8)) & 255u);
}

vec3 pixel(ivec2 at)
{
    ivec2 i = clamp(at, ivec2(0), u_source.zw - 1);
    int column = i.x * 3;
    int line = u_source.y + i.y;
    return vec3(float(byte_at(column, line)), float(byte_at(column + 1, line)), float(byte_at(column + 2, line))) / 255.0;
}

vec3 shown(vec2 place)
{
    vec2 size = vec2(u_source.zw) * (u_rgb24 != 0 ? 1.0 : float(u_scale));
    vec2 p = clamp(place * size, vec2(0.5), size - 0.5) - 0.5;
    vec2 i = floor(p);
    vec2 sharp = max(u_output / size, vec2(1.0));
    vec2 f = clamp((p - i - 0.5) * sharp + 0.5, 0.0, 1.0);
    if (u_rgb24 != 0) {
        ivec2 n = ivec2(i);
        vec3 top = mix(pixel(n), pixel(n + ivec2(1, 0)), f.x);
        vec3 bottom = mix(pixel(n + ivec2(0, 1)), pixel(n + ivec2(1, 1)), f.x);
        return mix(top, bottom, f.y);
    } else {
        vec2 at = vec2(u_source.xy * u_scale) + i + 0.5 + f;
        vec3 c = texture(u_picture, at / vec2(float(1024 * u_scale), float(512 * u_scale))).rgb;
        // stored as c * 8: 31 is to be white
        return min(c * (255.0 / 248.0), vec3(1.0));
    }
}

void main()
{
#ifdef TELEVISION
    vec2 aside = vec2(u_shift, 0.0);
    vec3 c = vec3(shown(v_at + aside).r, shown(v_at).g, shown(v_at - aside).b);
    float wave = texture(u_waves, vec2(v_wave.y, 0.5)).r + texture(u_waves, vec2(v_wave.x, 0.5)).g - 1.0;
    o_colour = vec4(clamp(c + c * (1.0 - c) * wave * 2.0, 0.0, 1.0), 1.0);
#else
    o_colour = vec4(shown(v_at), 1.0);
#endif
}
)";

// ---- the backend -----------------------------------------------------------------

struct GlBackend : GlesBackend {
    bool no_snapshot = false;       // it was tried and there is no room for it
    bool clears_fail = false;       // glClear() does not always do its work: old PowerVR drivers, says Chromium's list of driver faults

    GLuint picture = 0, snapshot = 0, raw = 0;
    GLuint picture_fbo = 0, snapshot_fbo = 0, raw_fbo = 0;
    GLuint smooth_fbo = 0;          // the picture again, for drawing with several samples a pixel; 0 without smooth edges
    GLuint draw_program = 0, to_raw_program = 0, to_picture_program = 0, present_program = 0;
    GLuint vaos[3] = {}, streams[3] = {}, quad_vao = 0, quad_buffer = 0;     // the first ones are taken in turn
    unsigned stream_at = 0;
    GLint u_size = -1, u_scale = -1, u_blend = -1, u_pass = -1, u_check = -1, u_squeeze = -1, u_haze = -1;
    GLint raw_rect = -1, raw_size = -1, raw_scale = -1;
    GLint pic_rect = -1, pic_size = -1, pic_scale = -1;
    GLint out_source = -1, out_output = -1, out_scale = -1, out_rgb24 = -1, out_share = -1, out_shift = -1;

    std::vector<Vertex> batch;      // of all that waits
    std::vector<Batch> batches;     // the last one is open if is_open
    bool is_open = false;
    std::vector<Box> boxes;         // of the primitives in an open SUB_TEXTURED batch: they must not overlap
    uint16_t dirty[BLOCKS_Y] = {};  // a bit for each block of a row: the picture side is newer there

    // ---- making and unmaking ----------------------------------------------------
    static GLuint texture(GLenum format, int w, int h, GLint filter)
    {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        return t;
    }

    bool create() override
    {
        for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; i++) {}     // not ours
        GLint largest = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largest);
        if (largest < VRAM_W) {
            port_log("gpu_gles: textures of %d are too small", largest);
            return false;
        }
        while (scale > 1 && VRAM_W * scale > largest)
            scale--;

        const char *chip = reinterpret_cast<const char *>(glGetString(GL_RENDERER)), *with = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        clears_fail = chip && with && strstr(chip, "PowerVR") && strstr(with, "OpenGL ES 3.0");
        glActiveTexture(GL_TEXTURE0);
        picture = texture(GL_RGBA8, VRAM_W * scale, VRAM_H * scale, GL_LINEAR);
        raw = texture(GL_R16UI, VRAM_W, VRAM_H, GL_NEAREST);
        picture_fbo = gles_framebuffer(picture);
        raw_fbo = gles_framebuffer(raw);
        if (!picture_fbo || !raw_fbo || !gl_ok("making the textures") || scale > g_highest_scale)
            return false;

        common();
        glBindVertexArray(0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        const Multisample several = better.soft_edges ? Multisample::find() : Multisample();
        if (several.attach && several.works())
            smooth_fbo = several.framebuffer(picture);
        if (!gl_ok("making the picture for smooth edges")) {
            glDeleteFramebuffers(1, &smooth_fbo);
            smooth_fbo = 0;
        }
        gpu_gles_is = {better.full_colour, better.soft_textures, smooth_fbo != 0};
        port_log("gpu_gles: scale %d%s%s%s%s", scale, better.full_colour ? ", full colour" : "", better.soft_textures ? ", smooth textures" : "",
                 smooth_fbo ? ", smooth edges" : better.soft_edges ? ", smooth edges are not possible" : "", better.television ? ", as an old television" : "");
        const std::string head = std::string("#version 300 es\n") + (better.full_colour ? "#define FULL\n" : "") + (better.soft_textures ? "#define SOFT\n" : "") +
                                 (smooth_fbo ? "#define EDGES\n" : "") + (better.haze ? "#define HAZE\n" : "") +
                                 (better.sharp ? "#define SHARP\n" : "") + (better.soft_holes ? "#define HOLES\n" : "");
        std::string draw_fs = DRAW_FS;
        draw_fs.replace(draw_fs.find("SHARP_HERE"), strlen("SHARP_HERE"), SHARP_GLSL);
        draw_program = gles_program((head + DRAW_VS).c_str(), (head + draw_fs).c_str(), "draw");
        to_raw_program = gles_program(QUAD_VS, TO_RAW_FS, "to_raw");
        to_picture_program = gles_program(QUAD_VS, TO_PICTURE_FS, "to_picture");
        const std::string present_head = std::string("#version 300 es\n") + (better.television ? "#define TELEVISION\n" : "");
        present_program = gles_program((present_head + PRESENT_VS).c_str(), (present_head + PRESENT_FS).c_str(), "present");
        if (!draw_program || !to_raw_program || !to_picture_program || !present_program)
            return false;

        glUseProgram(draw_program);
        u_size = glGetUniformLocation(draw_program, "u_size");
        u_scale = glGetUniformLocation(draw_program, "u_scale");
        u_squeeze = glGetUniformLocation(draw_program, "u_squeeze");
        u_pass = glGetUniformLocation(draw_program, "u_pass");
        u_check = glGetUniformLocation(draw_program, "u_check");
        u_blend = glGetUniformLocation(draw_program, "u_blend");
        u_haze = glGetUniformLocation(draw_program, "u_haze");
        glUniform1i(glGetUniformLocation(draw_program, "u_raw"), 0);
        glUniform1i(glGetUniformLocation(draw_program, "u_snapshot"), 1);
        glUniform2f(u_size, float(VRAM_W * scale), float(VRAM_H * scale));
        glUniform1i(u_scale, scale);

        glUseProgram(to_raw_program);
        raw_rect = glGetUniformLocation(to_raw_program, "u_rect");
        raw_size = glGetUniformLocation(to_raw_program, "u_size");
        raw_scale = glGetUniformLocation(to_raw_program, "u_scale");
        glUniform1i(glGetUniformLocation(to_raw_program, "u_picture"), 0);
        glUniform2f(raw_size, float(VRAM_W), float(VRAM_H));
        glUniform1i(raw_scale, scale);

        glUseProgram(to_picture_program);
        pic_rect = glGetUniformLocation(to_picture_program, "u_rect");
        pic_size = glGetUniformLocation(to_picture_program, "u_size");
        pic_scale = glGetUniformLocation(to_picture_program, "u_scale");
        glUniform1i(glGetUniformLocation(to_picture_program, "u_raw"), 0);
        glUniform2f(pic_size, float(VRAM_W * scale), float(VRAM_H * scale));
        glUniform1i(pic_scale, scale);

        glUseProgram(present_program);
        out_source = glGetUniformLocation(present_program, "u_source");
        out_output = glGetUniformLocation(present_program, "u_output");
        out_scale = glGetUniformLocation(present_program, "u_scale");
        out_rgb24 = glGetUniformLocation(present_program, "u_rgb24");
        glUniform1i(glGetUniformLocation(present_program, "u_picture"), 0);
        glUniform1i(glGetUniformLocation(present_program, "u_raw"), 1);
        glUniform1i(glGetUniformLocation(present_program, "u_waves"), 2);
        out_share = glGetUniformLocation(present_program, "u_share");
        out_shift = glGetUniformLocation(present_program, "u_shift");
        glUniform1i(out_scale, scale);

        glGenVertexArrays(1, &quad_vao);
        glGenBuffers(1, &quad_buffer);
        glBindVertexArray(quad_vao);
        glBindBuffer(GL_ARRAY_BUFFER, quad_buffer);
        const float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
        glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glGenVertexArrays(3, vaos);
        glGenBuffers(3, streams);
        auto at = [](size_t offset) { return reinterpret_cast<const void *>(offset); };
        for (int n = 0; n < 3; n++) {
            glBindVertexArray(vaos[n]);
            glBindBuffer(GL_ARRAY_BUFFER, streams[n]);
            for (GLuint i = 0; i <= 9; i++)
                glEnableVertexAttribArray(i);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, pos)));
            glVertexAttribIPointer(1, 4, GL_SHORT, sizeof(Vertex), at(offsetof(Vertex, p01)));
            glVertexAttribIPointer(2, 4, GL_SHORT, sizeof(Vertex), at(offsetof(Vertex, p2clut)));
            const size_t bytes[7] = {offsetof(Vertex, c0),   offsetof(Vertex, c1),      offsetof(Vertex, c2),
                                     offsetof(Vertex, uv01), offsetof(Vertex, uv2page), offsetof(Vertex, window), offsetof(Vertex, haze)};
            for (int i = 0; i < 7; i++)
                glVertexAttribIPointer(GLuint(3 + i), 4, GL_UNSIGNED_BYTE, sizeof(Vertex), at(bytes[i]));
        }

        // Everything black, on both sides.
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, picture_fbo);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, raw_fbo);
        const GLuint zero[4] = {0, 0, 0, 0};
        glClearBufferuiv(GL_COLOR, 0, zero);
        memset(dirty, 0, sizeof dirty);
        batch.clear();
        batches.clear();
        boxes.clear();
        is_open = false;
        return gl_ok("making the backend");
    }

    // The snapshot is as large as the picture and the game hardly ever needs it: it is made when it is first asked for.
    bool have_snapshot()
    {
        if (snapshot_fbo || no_snapshot)
            return snapshot_fbo;
        glActiveTexture(GL_TEXTURE0);
        snapshot = texture(GL_RGBA8, VRAM_W * scale, VRAM_H * scale, GL_NEAREST);
        snapshot_fbo = gles_framebuffer(snapshot);
        no_snapshot = !gl_ok("making the snapshot") || !snapshot_fbo || !g_snapshot_fits;
        if (no_snapshot) {
            port_log("gpu_gles: no snapshot: the mask is not checked, copies are at scale 1");
            glDeleteFramebuffers(1, &snapshot_fbo);
            glDeleteTextures(1, &snapshot);
            snapshot = snapshot_fbo = 0;
        }
        return snapshot_fbo;
    }

    void destroy(bool context_alive) override
    {
        if (context_alive) {
            const GLuint textures[3] = {picture, snapshot, raw};
            const GLuint fbos[4] = {smooth_fbo, picture_fbo, snapshot_fbo, raw_fbo};
            glDeleteFramebuffers(4, fbos);
            glDeleteTextures(3, textures);
            glDeleteVertexArrays(3, vaos);
            glDeleteVertexArrays(1, &quad_vao);
            glDeleteBuffers(3, streams);
            glDeleteBuffers(1, &quad_buffer);
            glDeleteProgram(draw_program);
            glDeleteProgram(to_raw_program);
            glDeleteProgram(to_picture_program);
            glDeleteProgram(present_program);
        }
        television.destroy(context_alive);
        no_snapshot = false;
        picture = snapshot = raw = smooth_fbo = picture_fbo = snapshot_fbo = raw_fbo = 0;
        draw_program = to_raw_program = to_picture_program = present_program = 0;
        quad_vao = quad_buffer = 0;
        memset(vaos, 0, sizeof vaos);
        memset(streams, 0, sizeof streams);
    }

    bool alive() const override { return raw_fbo; }
    ~GlBackend() override { destroy(true); }

    // ---- state that every pass wants ----------------------------------------------
    // Set each time: the program around the port may draw in the same context.
    static void common()
    {
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DITHER);           // on by default, and it may change the last bits of what is stored
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_SAMPLE_COVERAGE);
        glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        glDisable(GL_RASTERIZER_DISCARD);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }

    static void bind(int unit, GLuint t)
    {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindSampler(unit, 0);
        glBindTexture(GL_TEXTURE_2D, t);
    }

    // What draws binds this one: the fewer changes of it in a picture, the better.
    void to_picture() const { glBindFramebuffer(GL_FRAMEBUFFER, smooth_fbo ? smooth_fbo : picture_fbo); }

    // ---- the batches ---------------------------------------------------------------
    void close()
    {
        if (is_open)
            batches.back().count = batch.size() - batches.back().first;
        is_open = false;
        boxes.clear();
    }

    // Draws all that waits, in one go: the vertices are handed over once, and the picture stays the target.
    void submit()
    {
        close();
        if (batches.empty())
            return;
        common();
        to_picture();
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glEnable(GL_SCISSOR_TEST);
        glUseProgram(draw_program);
        bind(1, snapshot);
        bind(0, raw);
        // New storage each time, and buffers in turn: no driver has to wait for what is being drawn.
        const unsigned n = stream_at++ % 3;
        glBindVertexArray(vaos[n]);
        glBindBuffer(GL_ARRAY_BUFFER, streams[n]);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(batch.size() * sizeof(Vertex)), batch.data(), GL_STREAM_DRAW);
        for (const Batch &b : batches) {
            const State &s = b.state;
            const Box &c = s.clip;
            const float left = s.still * float(scale) * (1 - s.width);
            const int x0 = int(lroundf(float(c.x0 * scale) * s.width + left)), x1 = int(lroundf(float(c.x1 * scale) * s.width + left));
            glScissor(x0, c.y0 * scale, x1 - x0, (c.y1 - c.y0) * scale);
            glUniform2f(u_squeeze, s.width, left);
            glUniform1i(u_check, s.check);
            if (better.haze)
                glUniform3f(u_haze, float(s.haze >> 16 & 255), float(s.haze >> 8 & 255), float(s.haze & 255));
            draw_kind(s.kind, s.mask_pass, [&](int pass, bool blended) {
                gpu_gles_work.batches++;
                glUniform1i(u_pass, pass);
                glUniform1i(u_blend, blended);
                glDrawArrays(GL_TRIANGLES, GLint(b.first), GLsizei(b.count));
            });
        }
        batches.clear();
        batch.clear();
    }

    // ---- the two sides --------------------------------------------------------------
    static Box blocks_of(const Box &b)
    {
        return {b.x0 / BLOCK, b.y0 / BLOCK, (b.x1 + BLOCK - 1) / BLOCK, (b.y1 + BLOCK - 1) / BLOCK};
    }

    void mark_dirty(const Box &b)
    {
        Box k = blocks_of(b);
        for (int y = k.y0; y < k.y1; y++)
            for (int x = k.x0; x < k.x1; x++)
                dirty[y] |= uint16_t(1u << x);
    }

    // The texture side has just been written over all of b: blocks wholly inside it are up to date.
    void mark_clean(const Box &b)
    {
        for (int y = (b.y0 + BLOCK - 1) / BLOCK; y < b.y1 / BLOCK; y++)
            for (int x = (b.x0 + BLOCK - 1) / BLOCK; x < b.x1 / BLOCK; x++)
                dirty[y] &= uint16_t(~(1u << x));
    }

    bool is_dirty(int x, int y, int w, int h) const
    {
        bool found = false;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            Box k = blocks_of({px, py, px + pw, py + ph});
            for (int by = k.y0; by < k.y1; by++)
                for (int bx = k.x0; bx < k.x1; bx++)
                    if (dirty[by] >> bx & 1)
                        found = true;
        });
        return found;
    }

    // Brings the texture side up to date in an area. What waits in the batch is drawn first: it is part of what has to be there.
    void clean(int x, int y, int w, int h)
    {
        if (!is_dirty(x, y, w, h))
            return;
        gpu_gles_work.turns++;
        submit();
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, raw_fbo);
        glViewport(0, 0, VRAM_W, VRAM_H);
        glUseProgram(to_raw_program);
        bind(0, picture);
        glBindVertexArray(quad_vao);
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            Box k = blocks_of({px, py, px + pw, py + ph});
            for (int by = k.y0; by < k.y1; by++) {
                for (int bx = k.x0; bx < k.x1; bx++) {
                    if (!(dirty[by] >> bx & 1))
                        continue;
                    int end = bx + 1;           // a run of dirty blocks in one quad
                    while (end < k.x1 && (dirty[by] >> end & 1))
                        end++;
                    glUniform4f(raw_rect, float(bx * BLOCK), float(by * BLOCK), float((end - bx) * BLOCK), float(BLOCK));
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    for (int i = bx; i < end; i++)
                        dirty[by] &= uint16_t(~(1u << i));
                    bx = end - 1;
                }
            }
        });
    }

    void take_snapshot(const Box &b)
    {
        common();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, picture_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, snapshot_fbo);
        glBlitFramebuffer(b.x0 * scale, b.y0 * scale, b.x1 * scale, b.y1 * scale, b.x0 * scale, b.y0 * scale, b.x1 * scale,
                          b.y1 * scale, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    // ---- primitives ------------------------------------------------------------------
    // Makes the batch ready for a primitive that may write the pixels of `area`; false if it can write none.
    bool begin(const GpuStyle &s, Box area, uint32_t haze = 0)
    {
        Box clip = clip_of(s);
        area = area.cut(clip);
        if (area.empty())
            return false;

        State want;
        want.clip = clip;
        want.haze = haze;
        want.width = width, want.still = still;
        if (width != 1) {               // from here on where it comes to
            area.x0 = std::max(int(floorf(still + (float(area.x0) - still) * width)), 0);
            area.x1 = std::min(int(ceilf(still + (float(area.x1) - still) * width)), VRAM_W);
        }
        want.check = s.check_mask && have_snapshot();
        want.kind = kind_in_part(s, merge);
        want.mask_pass = s.semi && s.set_mask;
        if (s.set_mask || s.check_mask)
            stop_merging("the mask");
        bool overlaps = false;
        if (want.kind == SUB_TEXTURED)
            for (const Box &b : boxes)
                overlaps = overlaps || b.meets(area);
        if (s.check_mask || batch.size() >= MOST_VERTICES)
            submit();
        if (want.check)
            take_snapshot(area);
        if (!is_open || overlaps || !want.like(batches.back().state) || !join(batches.back().state.kind, want.kind) || !join_haze(batches.back().state.haze, want.haze)) {
            close();
            batches.push_back({want, batch.size(), 0});
            is_open = true;
        }
        if (want.kind == SUB_TEXTURED)
            boxes.push_back(area);
        pending = area;
        return true;
    }

    float width = 1, still = 0;
    void squeeze(float w, float s) override { width = w, still = s; }

    void end(const GpuStyle &s)
    {
        mark_dirty(pending);
        if (s.check_mask)
            submit();            // the next one has to see what this one wrote
    }
    Box pending = {};

    // Converts what a textured primitive looks at: the texels u0..u1 x v0..v1 (inclusive) and the CLUT.
    void clean_texture(const GpuStyle &s, int u0, int v0, int u1, int v1)
    {
        if (s.window_mask_x)
            u0 = 0, u1 = 255;
        if (s.window_mask_y)
            v0 = 0, v1 = 255;
        int shift = s.depth == 0 ? 2 : s.depth == 1 ? 1 : 0;
        const int w = (u1 >> shift) - (u0 >> shift) + 1, h = v1 - v0 + 1;
        if (is_dirty(s.page_x + (u0 >> shift), s.page_y + v0, w, h) && s.semi)
            stop_merging("a texture that was drawn");       // from now on bit 15 of what is drawn counts
        clean(s.page_x + (u0 >> shift), s.page_y + v0, w, h);
        if (s.depth < 2)
            clean(s.clut_x, s.clut_y, s.depth == 0 ? 16 : 256, 1);
    }

    static Vertex common_vertex(const GpuStyle &s)
    {
        Vertex o = {};
        o.c0[3] = uint8_t((s.textured ? F_TEXTURED : 0) | (s.raw_texture ? F_RAW : 0) | (s.semi ? F_SEMI : 0) | (s.dither ? F_DITHER : 0) |
                          (s.set_mask ? F_SET_MASK : 0));
        o.c1[3] = uint8_t(s.depth | (s.sharp ? M_SHARP : 0) | (s.holes ? M_HOLES : 0));
        o.c2[3] = s.blend;
        o.p2clut[2] = int16_t(s.clut_x);
        o.p2clut[3] = int16_t(s.clut_y);
        o.uv2page[2] = uint8_t(s.page_x / 64);
        o.uv2page[3] = uint8_t(s.page_y / 256);
        o.window[0] = s.window_mask_x;
        o.window[1] = s.window_mask_y;
        o.window[2] = s.window_x;
        o.window[3] = s.window_y;
        return o;
    }

    void corner(const Vertex &model, float x, float y)
    {
        batch.push_back(model);
        batch.back().pos[0] = x;
        batch.back().pos[1] = y;
        batch.back().pos[2] = 1;
    }

    void quad(const Vertex &model, float x0, float y0, float x1, float y1)
    {
        corner(model, x0, y0);
        corner(model, x1, y0);
        corner(model, x0, y1);
        corner(model, x0, y1);
        corner(model, x1, y0);
        corner(model, x1, y1);
    }

    void exact_triangle(const GpuStyle &s, const GpuVertex v[3])
    {
        const Exact &a = v[0].exact, &b = v[1].exact, &c = v[2].exact;
        Box box = {int(floorf(std::min({a.x, b.x, c.x}))), int(floorf(std::min({a.y, b.y, c.y}))), int(ceilf(std::max({a.x, b.x, c.x}))) + 1,
                   int(ceilf(std::max({a.y, b.y, c.y}))) + 1};
        if (!box.meets(clip_of(s)))
            return;
        const GpuTexels shown(v);
        if (s.textured)
            clean_texture(s, shown.u0, shown.v0, shown.u1, shown.v1);
        if (!begin(s, box, better.haze ? haze_of(s, v) : 0))
            return;
        Vertex m = common_vertex(s);
        m.c0[3] |= F_EXACT;
        m.uv01[2] = uint8_t(shown.u0), m.uv01[3] = uint8_t(shown.v0);
        m.uv2page[0] = uint8_t(shown.u1), m.uv2page[1] = uint8_t(shown.v1);
        for (int i = 0; i < 3; i++) {
            m.c0[0] = v[i].r, m.c0[1] = v[i].g, m.c0[2] = v[i].b;
            m.uv01[0] = v[i].u, m.uv01[1] = v[i].v;
            m.haze[0] = v[i].haze;
            m.p01[0] = v[i].exact.u, m.p01[1] = v[i].exact.v;
            corner(m, v[i].exact.x * float(scale), v[i].exact.y * float(scale));
            // The same for every triangle that has this vertex: else GL may round its place differently in two of them and leave a hole.
            batch.back().pos[2] = v[i].exact.z / 65536.0f;
        }
        end(s);
    }

    void triangle(const GpuStyle &s, const GpuVertex in[3]) override
    {
        if (in[0].exact.z > 0)
            return exact_triangle(s, in);
        GpuVertex v[3] = {in[0], in[1], in[2]};
        int area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[1].y - v[0].y) * (v[2].x - v[0].x);
        if (area == 0)
            return;
        if (area < 0)
            std::swap(v[1], v[2]);
        int min_x = std::min({v[0].x, v[1].x, v[2].x}), max_x = std::max({v[0].x, v[1].x, v[2].x});
        int min_y = std::min({v[0].y, v[1].y, v[2].y}), max_y = std::max({v[0].y, v[1].y, v[2].y});
        if (max_x - min_x >= VRAM_W || max_y - min_y >= VRAM_H)
            return;             // the hardware draws nothing of these
        Box box = {min_x, min_y, max_x + 1, max_y + 1};
        Box clip = clip_of(s);
        if (!box.meets(clip))
            return;
        if (s.textured)
            clean_texture(s, std::min({v[0].u, v[1].u, v[2].u}), std::min({v[0].v, v[1].v, v[2].v}),
                          std::max({v[0].u, v[1].u, v[2].u}), std::max({v[0].v, v[1].v, v[2].v}));
        if (!begin(s, box, better.haze ? haze_of(s, v) : 0))
            return;

        Vertex m = common_vertex(s);
        if (s.textured && is_flat(v))
            m.c0[3] |= F_FLAT;
        uint8_t *colours[3] = {m.c0, m.c1, m.c2};
        for (int i = 0; i < 3; i++) {
            colours[i][0] = v[i].r;
            colours[i][1] = v[i].g;
            colours[i][2] = v[i].b;
            m.haze[i] = v[i].haze;
        }
        m.p01[0] = v[0].x, m.p01[1] = v[0].y, m.p01[2] = v[1].x, m.p01[3] = v[1].y;
        m.p2clut[0] = v[2].x, m.p2clut[1] = v[2].y;
        m.uv01[0] = v[0].u, m.uv01[1] = v[0].v, m.uv01[2] = v[1].u, m.uv01[3] = v[1].v;
        m.uv2page[0] = v[2].u, m.uv2page[1] = v[2].v;
        cover(m, v);
        end(s);
    }

    // Geometry that holds every sample of the triangle well inside: its edges moved out by a pixel of the picture, or, where a sharp corner
    // would run far away, the box around it. The vertices of the triangle are at the centres of their samples.
    void cover(const Vertex &m, const GpuVertex v[3])
    {
        float x[3], y[3], nx[3], ny[3];
        for (int i = 0; i < 3; i++) {
            x[i] = float(v[i].x * scale) + 0.5f;
            y[i] = float(v[i].y * scale) + 0.5f;
        }
        for (int i = 0; i < 3; i++) {       // the normal that points out of the edge i -> i+1
            float dx = x[(i + 1) % 3] - x[i], dy = y[(i + 1) % 3] - y[i];
            float length = __builtin_sqrtf(dx * dx + dy * dy);
            nx[i] = dy / length;
            ny[i] = -dx / length;
        }
        float ox[3], oy[3];
        for (int i = 0; i < 3; i++) {
            int before = (i + 2) % 3;
            float d = 1.0f + nx[i] * nx[before] + ny[i] * ny[before];
            if (d < 0.2f) {
                quad(m, std::min({x[0], x[1], x[2]}) - 1.0f, std::min({y[0], y[1], y[2]}) - 1.0f, std::max({x[0], x[1], x[2]}) + 1.0f,
                     std::max({y[0], y[1], y[2]}) + 1.0f);
                return;
            }
            ox[i] = x[i] + (nx[i] + nx[before]) / d;
            oy[i] = y[i] + (ny[i] + ny[before]) / d;
        }
        for (int i = 0; i < 3; i++)
            corner(m, ox[i], oy[i]);
    }

    // One rectangle, its pixels [x, x+w) x [y, y+h) being the cover too.
    void cell(Vertex m, int x, int y, int w, int h)
    {
        m.c0[3] |= F_RECT;
        m.p01[0] = int16_t(x), m.p01[1] = int16_t(y), m.p01[2] = int16_t(x + w), m.p01[3] = int16_t(y + h);
        quad(m, float(x * scale), float(y * scale), float((x + w) * scale), float((y + h) * scale));
    }

    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override
    {
        if (w <= 0 || h <= 0)
            return;
        Box box = {c.x, c.y, c.x + w, c.y + h};
        if (!box.meets(clip_of(s)))
            return;
        if (s.textured) {
            bool wraps_u = c.u + w > 256, wraps_v = c.v + h > 256;
            clean_texture(s, wraps_u ? 0 : c.u, wraps_v ? 0 : c.v, wraps_u ? 255 : c.u + w - 1, wraps_v ? 255 : c.v + h - 1);
        }
        if (!begin(s, box))
            return;
        Vertex m = common_vertex(s);
        m.c0[0] = c.r, m.c0[1] = c.g, m.c0[2] = c.b;
        m.uv01[0] = c.u, m.uv01[1] = c.v;
        cell(m, c.x, c.y, w, h);
        end(s);
    }

    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override
    {
        int steps = std::max(std::abs(b.x - a.x), std::abs(b.y - a.y));
        if (steps >= VRAM_W)
            return;             // gpu.cpp drops these already
        GpuStyle style = s;
        style.textured = style.raw_texture = false;
        Box box = {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x) + 1, std::max(a.y, b.y) + 1};
        if (!begin(style, box))
            return;

        Vertex m = common_vertex(style);
        line_pixels(a, b, [&](int x, int y, uint8_t red, uint8_t green, uint8_t blue) {
            m.c0[0] = red, m.c0[1] = green, m.c0[2] = blue;
            cell(m, x, y, 1, 1);
        });
        end(style);
    }

    // ---- areas ---------------------------------------------------------------------------
    void fill(int x, int y, int w, int h, uint16_t colour) override
    {
        if (w <= 0 || h <= 0)
            return;
        if (clears_fail) {
            const float narrowed = width;
            width = 1;
            GpuStyle s = {};
            s.clip_x1 = VRAM_W - 1, s.clip_y1 = VRAM_H - 1;
            s.set_mask = colour >> 15;
            wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
                GpuVertex c = {};
                c.x = int16_t(px), c.y = int16_t(py);
                c.r = uint8_t((colour & 31) * 8), c.g = uint8_t((colour >> 5 & 31) * 8), c.b = uint8_t((colour >> 10 & 31) * 8);
                rect(s, c, pw, ph);
            });
            width = narrowed;
            return;
        }
        submit();
        common();
        glEnable(GL_SCISSOR_TEST);
        const float r = float((colour & 31) * 8) / 255.0f, g = float((colour >> 5 & 31) * 8) / 255.0f;
        const float b = float((colour >> 10 & 31) * 8) / 255.0f, a = float(colour >> 15);
        // Only the picture side: the texture side follows when somebody looks there, which for the place of the picture is never.
        to_picture();
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            glScissor(px * scale, py * scale, pw * scale, ph * scale);
            glClearColor(r, g, b, a);
            glClear(GL_COLOR_BUFFER_BIT);
            mark_dirty({px, py, px + pw, py + ph});
        });
        glDisable(GL_SCISSOR_TEST);
    }

    void upload(int x, int y, int w, int h, const uint16_t *pixels) override
    {
        if (w <= 0 || h <= 0)
            return;
        submit();
        common();
        bind(0, raw);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, w);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, px, py, pw, ph, GL_RED_INTEGER, GL_UNSIGNED_SHORT, pixels + size_t(oy) * w + ox);
        });
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

        to_picture();
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glUseProgram(to_picture_program);
        glBindVertexArray(quad_vao);
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            glUniform4f(pic_rect, float(px * scale), float(py * scale), float(pw * scale), float(ph * scale));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            mark_clean({px, py, px + pw, py + ph});
        });
    }

    // Through the snapshot texture: source and target are the same texture and may overlap. Only the picture side is copied, the texture
    // side follows when asked. The hardware goes row by row from the top, so a target a little below its source repeats rows.
    void copy(int from_x, int from_y, int x, int y, int w, int h) override
    {
        if (w <= 0 || h <= 0)
            return;
        submit();
        if (!have_snapshot()) {
            std::vector<uint16_t> row(static_cast<size_t>(w));
            for (int j = 0; j < h; j++) {
                read(from_x, from_y + j, w, 1, row.data());
                upload(x, y + j, w, 1, row.data());
            }
            return;
        }
        common();
        const int down = (y - from_y) & (VRAM_H - 1);
        if (down > 0 && down < h) {
            for (int row = 0; row < h; row++)
                copy_area(from_x, from_y + row, x, y + row, w, 1);
        } else {
            copy_area(from_x, from_y, x, y, w, h);
        }
    }

    void copy_area(int from_x, int from_y, int x, int y, int w, int h)
    {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, picture_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, snapshot_fbo);
        const int s = scale;
        wrapped(from_x, from_y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            glBlitFramebuffer(px * s, py * s, (px + pw) * s, (py + ph) * s, ox * s, oy * s, (ox + pw) * s, (oy + ph) * s,
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
        });
        glBindFramebuffer(GL_READ_FRAMEBUFFER, snapshot_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, picture_fbo);
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            glBlitFramebuffer(ox * s, oy * s, (ox + pw) * s, (oy + ph) * s, px * s, py * s, (px + pw) * s, (py + ph) * s,
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
            mark_dirty({px, py, px + pw, py + ph});
        });
    }

    void read(int x, int y, int w, int h, uint16_t *pixels) override
    {
        if (w <= 0 || h <= 0)
            return;
        submit();
        clean(x, y, w, h);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, raw_fbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        std::vector<uint32_t> buffer;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            buffer.resize(size_t(pw) * ph * 4);
            glReadPixels(px, py, pw, ph, GL_RGBA_INTEGER, GL_UNSIGNED_INT, buffer.data());
            for (int row = 0; row < ph; row++)
                for (int column = 0; column < pw; column++)
                    pixels[size_t(oy + row) * w + ox + column] = uint16_t(buffer[(size_t(row) * pw + column) * 4]);
        });
    }

    void present(const GpuDisplay &d) override
    {
        last = d;
        submit();
        if (window_w <= 0 || window_h <= 0)
            return;
        bool shown = d.enabled && d.w > 0 && d.h > 0;
        if (shown && d.rgb24)
            clean(d.x, d.y, (d.w * 3 + 1) / 2, d.h);
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, window_w, window_h);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (shown) {
            int w = 0, h = 0;
            place(d, w, h);
            glViewport((window_w - w) / 2, (window_h - h) / 2, w, h);
            glUseProgram(present_program);
            glUniform4i(out_source, d.x, d.y, d.w, d.h);
            glUniform2f(out_output, float(w), float(h));
            glUniform1i(out_rgb24, d.rgb24);
            if (better.television) {
                float share[2];
                television.use(2, w, h, share);
                glUniform2fv(out_share, 1, share);
                glUniform1f(out_shift, Television::SHIFT * float(h) / float(w));
            }
            bind(1, raw);
            bind(0, picture);
            glBindVertexArray(quad_vao);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        // once a picture is often enough: asking costs time
        gl_ok("in a picture");
    }
};

GlesBackend *g_gl;

}   // namespace

GpuBackend *gpu_gles_create(int scale, bool gles2, const GpuBetter &better)
{
    GlesBackend *b = gles2 ? gpu_gles2_new() : new GlBackend;
    b->merge = b->may_merge = g_merge;
    b->better = better;
    b->scale = std::min(std::max(scale, 1), MAX_SCALE);
    if (b->scale != scale)
        port_log("gpu_gles: scale %d is not possible, %d it is", scale, b->scale);
    if (!b->create_at_most()) {
        delete b;
        return nullptr;
    }
    g_gl = b;
    return b;
}

void gpu_gles_window(int width, int height)
{
    if (g_gl) {
        g_gl->window_w = width;
        g_gl->window_h = height;
    }
}

void gpu_gles_stretch(bool whole_window)
{
    if (g_gl)
        g_gl->stretch = whole_window;
}

void gpu_gles_suspend()
{
    if (!g_gl || !g_gl->alive())
        return;
    g_gl->saved.resize(size_t(VRAM_W) * VRAM_H);
    g_gl->read(0, 0, VRAM_W, VRAM_H, g_gl->saved.data());
    if (!gl_ok("keeping VRAM"))
        port_log("gpu_gles: VRAM may not have been kept");
}

void gpu_gles_again()
{
    if (g_gl && g_gl->alive())
        g_gl->present(g_gl->last);
}

void gpu_gles_merge(bool on) { g_merge = on; }

void gpu_gles_pretend(int highest_scale, bool snapshot, bool few_bits)
{
    g_few_bits = few_bits;
    g_highest_scale = highest_scale;
    g_snapshot_fits = snapshot;
}

bool gpu_gles_resume(bool new_context)
{
    if (!g_gl)
        return true;
    if (new_context) {
        g_gl->destroy(false);
        if (!g_gl->create_at_most()) {
            port_log("gpu_gles: the new context cannot be set up");
            return false;
        }
        if (!g_gl->saved.empty())
            g_gl->upload(0, 0, VRAM_W, VRAM_H, g_gl->saved.data());
    }
    g_gl->saved.clear();
    g_gl->saved.shrink_to_fit();
    return true;
}
