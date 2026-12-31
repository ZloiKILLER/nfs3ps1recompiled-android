// The GPU backend on OpenGL ES 3.0. VRAM is there twice:
//  - the picture side: RGBA8, 1024*scale x 512*scale, everything that was drawn. A 5-bit part c is stored as c*8, bit 15 in alpha.
//  - the texture side: 1024x512 R16UI, the raw words, for texelFetch. What the GPU has drawn is not there yet; "dirty" cells say where,
//    and they are converted before anything looks at them.
// Row 0 of either texture (and of the framebuffers) is line 0 of VRAM, so nothing is turned over except on the way to the window.
//
// Coverage does not rely on GL's rasterisation rules, which leave samples on an edge to the implementation. The geometry is only a cover
// that is a little too big; the fragment shader decides with edge functions of whole numbers and the PS1's top-left rule, and interpolates colour
// and texture coordinates from the same numbers, rounded to the nearest as the software backend does. Pixel i of the picture stands for
// the PS1 position i/scale, so at scale 1 the samples are the PS1's integer positions, and at any scale a rectangle covers exactly the
// pixels that fill() and upload() write for it.
//
// A triangle with exact points (gpu_exact() in gpu.h) is an ordinary one for GL: it decides the coverage, and it interpolates with the depth.
//
// Three programs draw, see Look: what has many polygons does not pay for what few of them need. The pictures of a race and the smooth textures
// are apart from all this, see gles_fast.h. For them the program's memory has VRAM as well, as far as it was not drawn.
//
// Kept away from, as the lists of driver faults in Dolphin, PPSSPP and Chromium have them: buffers written while the chip reads them (Mali waits
// for them all the same), tables in shaders, & of whole vectors (Mali), "!" of a bool (Adreno), and targets changed in the middle of a picture.
#include <GLES3/gl3.h>

#include <cstddef>
#include <cstring>
#include <string>

#include "gles_fast.h"

int g_highest_scale = MAX_SCALE;
bool g_snapshot_fits = true, g_few_bits = false;
bool g_skip_hidden = true;
bool g_true_depth = false;
static bool g_merge = true;

namespace {

enum : uint8_t { F_TEXTURED = 1, F_RAW = 2, F_SEMI = 4, F_DITHER = 8, F_SET_MASK = 16, F_RECT = 32, F_EXACT = 64, F_FLAT = 128 };
enum : uint8_t { M_SHARP = 4, M_HOLES = 8, M_GLOW = 16, M_WHOLE = 32 };       // beside the depth

struct Place {
    float at[4];                // of the cover, in pixels of the picture, and 1; of an exact triangle: its own point and w. Then Depth::at()
};
// All else, apart from it: a picture that is shown again, moved, has the same once more, and the chip still has them. See Kept.
struct Vertex {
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
static_assert(sizeof(Vertex) == 44, "the attributes are set up for this layout");

// Which program draws a batch. ANY: something without a texture that all of them can draw.
enum Look : uint8_t { ANY, PLAIN, SHARPENED, READY, LOOKS };

struct State {
    Kind kind = OPAQUE;
    Look look = ANY;
    int stage = -1;             // the target: one of FastGles::stages, or the picture of all VRAM
    bool mask_pass = false;     // semi-transparent with "set mask": alpha is written by a pass of its own
    bool check = false;         // draw only where the snapshot's bit 15 is clear
    Box clip = {0, 0, VRAM_W, VRAM_H};
    float width = 1, still = 0; // squeeze()
    uint32_t haze = 0;          // haze_of()
    bool solid = false;         // it is of FastGles::Depth's solid ones
    bool mixed = false;         // of something only some texels are seen through, or bit 15 is to be set; else the LEAN shader does for what is READY
    bool whole = false;         // as solid as those, but it waits with the others: the shader for solid ones does for it
    bool like(const State &o) const     // but for the kind, the look and the haze
    {
        return stage == o.stage && mask_pass == o.mask_pass && check == o.check && clip.x0 == o.clip.x0 && clip.y0 == o.clip.y0 &&
               clip.x1 == o.clip.x1 && clip.y1 == o.clip.y1 && width == o.width && still == o.still;
    }
};

// What is plain may go along with what is sharp: draws cost too. The other way round all of the open one would become dear.
bool join_look(Look &open, Look next)
{
    if (next == ANY || open == next || (open == SHARPENED && next == PLAIN))
        return true;
    if (open != ANY)
        return false;
    open = next;
    return true;
}

struct Batch {
    State state;
    size_t first, count;        // of the numbers in its Pile
};

// ---- shaders -------------------------------------------------------------------

// Those for drawing get the version before them, and FULL, SOFT, EDGES, HAZE, SHARP and HOLES for what GpuBetter has on. Without these it is the PS1's own
// arithmetic, whole numbers all the way. SOLID, with these and with READY: only triangles with exact points and a texture, without holes and with nothing
// seen through them; with WHOLE too such triangles with whole points, or what of them lies well inside (see core()). The same arithmetic without any
// `discard`: with one many chips run the shader before they look at the depth.
const char *const DRAW_VS = R"(
#ifdef EDGES                // a pixel of which the triangle has only a part is not asked in its middle, which may be outside
#define ACROSS centroid
#else
#define ACROSS
#endif
precision highp float;
precision highp int;
layout(location = 0) in vec4 a_pos;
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
flat out ivec4 v_uv2page;   // the page in pixels of VRAM
flat out ivec4 v_window;    // the bits of u and v that stay, and what is put in place of the others
ACROSS out vec3 v_colour;   // of exact triangles
ACROSS out vec2 v_uv;
invariant gl_Position;
BACK_HERE
void main()
{
    v_p01 = a_p01;
    v_p2clut = a_p2clut;
    v_c0 = a_c0;
    v_c1 = a_c1;
    v_c2 = a_c2;
    v_uv01 = a_uv01;
    v_uv2page = ivec4(int(a_uv2page.x), int(a_uv2page.y), int(a_uv2page.z) * 64, int(a_uv2page.w) * 256);
    int mask_x = int(a_window.x) * 8;
    int mask_y = int(a_window.y) * 8;
    v_window = ivec4(255 - mask_x, 255 - mask_y, (int(a_window.z) * 8) & mask_x, (int(a_window.w) * 8) & mask_y);
#ifdef HAZE
    v_hazes = a_haze;
    v_haze = float(a_haze.x);
#endif
    v_colour = vec3(a_c0.rgb);
    v_uv = vec2(a_uv01.xy) + ((a_c0.a & 64u) != 0u ? vec2(a_p01.xy) / 256.0 : vec2(0.0));
    vec2 at = vec2(a_pos.x * u_squeeze.x + u_squeeze.y, a_pos.y);
    gl_Position = vec4((at / u_size * 2.0 - 1.0) * a_pos.z, deep() * a_pos.z, a_pos.z);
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
uniform int u_blend;        // 1: blending is on; 2: only the depth is wanted, of what is drawn wholly
uniform vec2 u_squeeze;
uniform vec2 u_origin;      // of the target, in pixels of the picture
flat in ivec4 v_p01;
flat in ivec4 v_p2clut;
flat in uvec4 v_c0;
flat in uvec4 v_c1;
flat in uvec4 v_c2;
flat in uvec4 v_uv01;
flat in ivec4 v_uv2page;
flat in ivec4 v_window;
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

// Which side of an edge that runs `along` the point p is on: 0 on the edge. Whole numbers under 2^24, which a float has exactly: chips do more with those.
float edge(vec2 along, vec2 p)
{
    return along.x * p.y - along.y * p.x;
}

// Samples on a left or top edge are in, on the others they are out.
float least(vec2 along)
{
    return along.y < 0.0 || (along.y == 0.0 && along.x > 0.0) ? 0.0 : 1.0;
}

#ifdef SOLID
#define LEAVE
#undef HOLES                // there are none: the texels as they are, unless SOFT mixes them
#undef SHARP
#else
#define LEAVE discard
#endif

// n / d, whole, of n >= d / 2; part: 1 / d. These chips do not divide whole numbers, and what the compiler makes of it is several times as long. The
// float is right to a small part of a step: it is taken a little too small, so it is the whole number or the one below.
uvec3 quotient(uvec3 n, uvec3 d, vec3 part)
{
    uvec3 q = uvec3(vec3(n) * part - 0.01);
    return q + uvec3(greaterThanEqual(n - q * d, d));
}

// Which of the PS1's pixels that is
ivec2 whole_pixels(ivec2 n)
{
    return ivec2(floor((vec2(n) + 0.5) / float(u_scale)));
}

uint word(int x, int y)
{
    return texelFetch(u_raw, ivec2(x & 1023, y), 0).r;
}

uint texel_at(ivec2 uv)
{
    uv.x = (uv.x & v_window.x) | v_window.z;
    uv.y = (uv.y & v_window.y) | v_window.w;
    int depth = int(v_c1.a & 3u);
    int page_x = v_uv2page.z;
    int y = v_uv2page.w + uv.y;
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

#define TEXEL uint
TEXEL near(vec2 i, float none)
{
    ivec2 at = ivec2(i);
    ivec2 inside = clamp(at, g_least, g_most);
    if (none > 0.5 && (inside.x != at.x || inside.y != at.y))
        return 0u;
    return texel_at(inside);
}

vec4 even(TEXEL texel)
{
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
    vec2 place = gl_FragCoord.xy + u_origin;
    ivec2 here = ivec2(place);
    ivec2 p = ivec2(int(floor((place.x - u_squeeze.y) / u_squeeze.x)), here.y);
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
#if defined(SOLID) && !defined(WHOLE)
    colour = clamp(ivec3(floor(v_colour + 0.5)), 0, 255);
    uv = clamp(ivec2(floor(v_uv + 0.5)), ivec2(v_uv01.zw), v_uv2page.xy);
#ifdef HAZE
    haze = v_haze;
#endif
#else
#ifndef WHOLE
    if ((flags & 32) != 0) {
        // the cover of a rectangle is the rectangle
        p = clamp(p, v_p01.xy * u_scale, v_p01.zw * u_scale - 1);
        ivec2 inside = p - v_p01.xy * u_scale;
        ivec2 pixel = whole_pixels(inside);
        uv = ivec2(v_uv01.xy) + pixel;
        uv.x = uv.x & 255;
        uv.y = uv.y & 255;
        colour = ivec3(v_c0.rgb);
#ifdef SHARP
        in_texel = (vec2(inside - pixel * u_scale) + 0.5) / float(u_scale);
        g_least = ivec2(v_uv01.xy);
        g_most = min(g_least + v_p01.zw - v_p01.xy - 1, ivec2(255));
#endif
    } else if ((flags & 64) != 0) {
        colour = clamp(ivec3(floor(v_colour + 0.5)), 0, 255);
        uv = clamp(ivec2(floor(v_uv + 0.5)), ivec2(v_uv01.zw), v_uv2page.xy);
#ifdef HAZE
        haze = v_haze;
#endif
    } else
#endif
    {
        // All from the third corner; its two edges in the PS1's pixels, the point in the picture's. So all three shares and the area are smaller by
        // u_scale than they are in the picture. A triangle is under 1024 x 512, so the sums below, 511 times the area at the most, stay under 2^32.
        vec2 c = vec2(v_p2clut.xy);
        vec2 a = vec2(v_p01.xy) - c;
        vec2 b = vec2(v_p01.zw) - c;
        float large = float(u_scale);
        vec2 at = vec2(p) - c * large;
#ifdef EDGES                    // what is inside the chip has said, for each sample: the pixel's own corner may lie outside by less than a pixel
        at = clamp(at, min(vec2(0.0), min(a, b)) * large, max(vec2(0.0), max(a, b)) * large - 1.0);
        p = ivec2(at + c * large);
#endif
        float w0 = edge(-b, at);
        float w1 = edge(a, at);
        float w2 = edge(a, b) * large - w0 - w1;
#ifdef EDGES
        w0 = max(w0, 0.0), w1 = max(w1, 0.0), w2 = max(w2, 0.0);
#else
        if (w0 < least(-b) || w1 < least(a) || w2 < least(b - a))
            LEAVE;
#endif
        uint s0 = uint(w0);
        uint s1 = uint(w1);
        uint s2 = uint(w2);
        uint area = s0 + s1 + s2;
        // the exact linear value, rounded to the nearest, halves up
        uvec3 twice = uvec3(2u * area);
        vec3 part = vec3(0.5 / float(area));
#ifdef HAZE
        haze = float(s0 * v_hazes.x + s1 * v_hazes.y + s2 * v_hazes.z) / float(area);
#endif
        colour = ivec3(quotient(2u * (s0 * v_c0.rgb + s1 * v_c1.rgb + s2 * v_c2.rgb) + area, twice, part));
        if ((flags & 128) != 0) {
            // A flat picture: u goes with x alone and v with y. Between the PS1's pixels the value may round to a texel the PS1 never comes
            // to: the last row and column would show what lies beside the picture in VRAM. So what is drawn texel for pixel has the texel
            // of the PS1's pixel, and what is stretched has the PS1's last one to the end of its last pixel.
            ivec2 from = v_p01.xy;
            ivec2 uv_from = ivec2(v_uv01.xy);
            bvec2 second = notEqual(v_p01.zw, from);
            ivec2 to = ivec2(second.x ? v_p01.z : v_p2clut.x, second.y ? v_p01.w : v_p2clut.y);
            ivec2 uv_to = ivec2(second.x ? int(v_uv01.z) : v_uv2page.x, second.y ? int(v_uv01.w) : v_uv2page.y);
            ivec2 size = abs(to - from);
            ivec2 steps = (uv_to - uv_from) * sign(to - from);
            ivec2 pixel = whole_pixels(p) * u_scale;
            ivec2 at = min(p, (max(from, to) - 1) * u_scale);
            // A polygon of the world is flat only by chance, and most that are so are small and far: where the texture is made so much smaller
            // that no pixel comes to the texel after the last one, it is drawn like those beside it.
            if ((more & 32) != 0 && abs(steps.x) * 2 > size.x * u_scale)
                at.x = p.x;
            if ((more & 32) != 0 && abs(steps.y) * 2 > size.y * u_scale)
                at.y = p.y;
            if (abs(steps.x) == size.x)
                at.x = pixel.x;
            if (abs(steps.y) == size.y)
                at.y = pixel.y;
            ivec2 whole = size * u_scale;
            uvec3 d = uvec3(2 * whole, 1);
            uv = ivec2(quotient(uvec3(2 * (uv_from * whole + steps * (at - from * u_scale)) + whole, 1), d, 1.0 / vec3(d)).xy);
#ifdef SHARP
            // a texel for each pixel, forwards or backwards; the last one is not drawn
            ivec2 back = ivec2(steps.x < 0 ? 1 : 0, steps.y < 0 ? 1 : 0);
            in_texel = (vec2(p - pixel) + 0.5) / large;
            in_texel = mix(in_texel, 1.0 - in_texel, vec2(back));
            g_least = min(uv_from, uv_to) + back;
            g_most = max(uv_from, uv_to) - 1 + back;
#endif
        } else {
            uv = ivec2(quotient(uvec3(2u * (s0 * v_uv01.xy + s1 * v_uv01.zw + s2 * uvec2(v_uv2page.xy)) + area, area), twice, part).xy);
        }
    }
    if (u_check != 0 && texelFetch(u_snapshot, here, 0).a > 0.25)
        LEAVE;
#endif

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
                LEAVE;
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
            ivec2 a = clamp(ivec2(whole), ivec2(v_uv01.zw), v_uv2page.xy);
            ivec2 b = clamp(ivec2(whole) + 1, ivec2(v_uv01.zw), v_uv2page.xy);
            vec4 sum = vec4(0.0);
            float sum15 = 0.0;
            add(a.x, a.y, (1.0 - f.x) * (1.0 - f.y), sum, sum15);
            add(b.x, a.y, f.x * (1.0 - f.y), sum, sum15);
            add(a.x, b.y, (1.0 - f.x) * f.y, sum, sum15);
            add(b.x, b.y, f.x * f.y, sum, sum15);
            t15 = sum15 * 2.0 >= sum.a ? 1u : 0u;
#ifdef HOLES
            if ((more & 8) != 0) {      // The edge is a pixel wide. What is seen through, as smoke, has none: it goes as the texels do.
                float steep = semi && t15 != 0u ? 1.0 : max(1.0 / max(max(step_uv.x, step_uv.y), 0.001), 1.0);
                drawn = clamp((sum.a - 0.5) * steep + 0.5, 0.0, 1.0);
                if (u_blend != 1)
                    drawn = step(u_blend == 0 ? 0.5 : 0.98, drawn);
            } else
#endif
                drawn = step(0.5, sum.a);
            if (drawn <= 0.0)
                LEAVE;
            t = sum.rgb / max(sum.a, 0.0001);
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
                LEAVE;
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
            LEAVE;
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
#ifndef SOLID
    else if ((more & 16) != 0) {        // a glow, see GLOW_RIM
        vec2 from_middle = v_uv / 32.0;
        float falls = max(1.0 - dot(from_middle, from_middle), 0.0);
#ifdef FULL
        level = tint * (falls * falls);
        value = ivec3(floor(level));
#else
        value = ivec3(floor(vec3(colour) * (falls * falls) + 0.5));
#ifdef FRACTIONS
        level = vec3(value);
#endif
#endif
    }
#endif
    int mode = int(v_c2.a);
)";

// The end of main(), the same for all programs
const char *const DRAW_END_FS = R"(
#ifdef HAZE
    // what is added or taken away gets less, it does not get the haze's colour
    level = mix(min(level, vec3(255.0)), semi_pixel && mode != 0 ? vec3(0.0) : u_haze, haze / 255.0);
    value = ivec3(floor(level + (haze > 0.0 ? 0.5 : 0.0)));
#endif
#ifdef FULL
    vec3 whole_colour = min(level, vec3(248.0)) / 255.0;    // 31 * 8 is the PS1's white
    vec3 quarter = whole_colour * 0.25;
#else
    if (shade) {
        if ((flags & 8) != 0)
            value += dither(ivec2(floor((vec2(p) + 0.5) / float(u_scale))));       // no chip divides whole numbers, see quotient()
        c5 = clamp(value, 0, 255) >> 3;
    }
    vec3 whole_colour = vec3(c5 * 8) / 255.0;
    vec3 quarter = vec3((c5 >> 2) * 8) / 255.0;             // F cut to 5 bits first, as the hardware does
#endif

#ifdef SOLID
    o_colour = vec4(whole_colour, 0.0);
    return;
#else
    if ((u_pass == 1 && semi_pixel) || (u_pass == 2 && semi_pixel == false))
        discard;
    if (u_pass == 3) {
        o_colour = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
#if defined(SHARP) || defined(HOLES)
    if (u_blend != 0 && u_pass == 0 && (more & 12) != 0) {      // the texels' shares: how much of what is there stays, how much is new
        float share = semi ? share15 : 0.0;
        float kept = share * (mode == 0 ? 0.5 : 1.0);
        float given = 1.0 - share * (mode == 0 ? 0.5 : mode == 3 ? 0.75 : 0.0);
        o_colour = vec4(whole_colour * given * drawn, 1.0 - drawn * (1.0 - kept));
        return;
    }
#endif
    if (semi_pixel) {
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
#endif
}
)";

// READY: triangles with exact points whose texture gles_fast.h has made ready, and those without one. The same result as from the shader above,
// with one look at a texture in place of eight. LEAN is for full colour that is drawn in one go and blended, and of which either every texel is seen
// through or none: it does not look for bit 15 beside the texture, and what is the same all over a polygon comes from its corners. DEPTH is for what only gives its depth and is not seen through: whether the pixel is wholly drawn is
// all it finds out, and the compiler drops the rest.
const char *const READY_VS = R"(
#ifdef EDGES
#define ACROSS centroid
#else
#define ACROSS
#endif
precision highp float;
precision highp int;
layout(location = 0) in vec4 a_pos;
layout(location = 1) in ivec4 a_p01;        // what is to be added to u v, in 256ths; the place of texel 0 0 of the page in the texture
layout(location = 2) in ivec4 a_p2clut;     // z: how far to the right the texels with bit 15 are, w: how many have it: 0 none, 1 all, 2 some
layout(location = 3) in uvec4 a_c0;
layout(location = 4) in uvec4 a_c1;
layout(location = 5) in uvec4 a_c2;
layout(location = 6) in uvec4 a_uv01;
layout(location = 7) in uvec4 a_uv2page;
#ifdef HAZE
layout(location = 9) in uvec4 a_haze;
ACROSS out float v_haze;
#endif
uniform vec2 u_size;
uniform vec2 u_squeeze;
uniform highp float u_ready_size;   // of the texture, in texels
flat out ivec4 v_how;       // the flags, M_HOLES or M_GLOW, the blend mode, how many have bit 15
flat out vec4 v_box;
flat out float v_second;
#ifdef LEAN
flat out vec4 v_lean;       // whether it is seen through; the factor of its own colour, and of what is there; how much of the haze's colour it gets
#endif
ACROSS out vec3 v_colour;
ACROSS out vec2 v_uv;
invariant gl_Position;
BACK_HERE
void main()
{
    v_how = ivec4(int(a_c0.a), int(a_c1.a & 24u), int(a_c2.a), a_p2clut.w);
    vec2 middle = vec2(a_p01.zw) + 0.5;
    v_uv = (vec2(a_uv01.xy) + vec2(a_p01.xy) / 256.0 + middle) / u_ready_size;
    v_box = (vec4(vec2(a_uv01.zw), vec2(a_uv2page.xy)) + middle.xyxy) / u_ready_size;
    v_second = float(a_p2clut.z) / u_ready_size;
#ifdef LEAN
    if ((v_how.x & 4) == 0 || ((v_how.x & 1) != 0 && v_how.w != 1))
        v_lean = vec4(0.0, 1.0, 0.0, 1.0);
    else
        v_lean = v_how.z == 0 ? vec4(1.0, 0.5, 0.5, 1.0) : vec4(1.0, v_how.z == 3 ? 0.25 : 1.0, 1.0, 0.0);
#endif
    v_colour = vec3(a_c0.rgb);
#ifdef HAZE
    v_haze = float(a_haze.x);
#endif
    vec2 at = vec2(a_pos.x * u_squeeze.x + u_squeeze.y, a_pos.y);
    gl_Position = vec4((at / u_size * 2.0 - 1.0) * a_pos.z, deep() * a_pos.z, a_pos.z);
}
)";

const char *const READY_FS = R"(
#ifdef EDGES
#define ACROSS centroid
#else
#define ACROSS
#endif
#define FRACTIONS
#ifdef SOLID
#undef HOLES
#endif
#ifdef FULL                 // else the PS1's own rounding, which 16 bits do not do
precision mediump float;
#else
precision highp float;
#endif
precision highp int;
uniform mediump sampler2D u_ready;
uniform highp float u_ready_size;
uniform int u_scale;
uniform int u_pass;
uniform int u_blend;
uniform highp vec2 u_squeeze;
uniform highp vec2 u_origin;
flat in ivec4 v_how;
flat in highp vec4 v_box;
flat in highp float v_second;
#ifdef LEAN
flat in vec4 v_lean;
#endif
ACROSS in vec3 v_colour;
ACROSS in highp vec2 v_uv;
#ifdef HAZE
uniform vec3 u_haze;
ACROSS in float v_haze;
#endif
out vec4 o_colour;

int dither(ivec2 n)
{
    int x = n.x & 3;
    int y = n.y & 3;
    return ((x ^ y) & 1) * 4 + (y & 1) * 2 + (((x ^ y) >> 1) & 1) - 4;
}

highp vec2 over, down;      // from this pixel to the next ones, in the texture

// The texture here, and `beside` it. A look mixes four texels. Where a pixel covers more than that, as on the road far away, it takes four looks all
// over the pixel: with one it would show some of them only, and others in the next picture.
vec4 looked(highp vec2 beside)
{
    highp vec2 a = over * u_ready_size, b = down * u_ready_size;
    if (max(dot(a, a), dot(b, b)) > 1.44) {
#define LOOK(x, y) texture(u_ready, clamp(v_uv + over * (x) + down * (y), v_box.xy, v_box.zw) + beside)
        vec4 sum = LOOK(-0.125, -0.375);        // added to one by one: a sum of nothing but looks has 16 bits
        sum += LOOK(0.375, -0.125);
        sum += LOOK(0.125, 0.375);
        sum += LOOK(-0.375, 0.125);
        return sum * 0.25;
    }
    return texture(u_ready, clamp(v_uv, v_box.xy, v_box.zw) + beside);
}
)";
// Their main(). This one ends with DRAW_END_FS or DEPTH_END_FS.
const char *const READY_MAIN_FS = R"(
void main()
{
    over = dFdx(v_uv), down = dFdy(v_uv);
    int flags = v_how.x;
    int more = v_how.y;
    int mode = v_how.z;
#ifndef FULL
    highp vec2 place = gl_FragCoord.xy + u_origin;
    ivec2 p = ivec2(int(floor((place.x - u_squeeze.y) / u_squeeze.x)), int(place.y));
#endif
#ifdef HAZE
    float haze = v_haze;
#endif
#ifdef HOLES
    vec2 step_uv = fwidth(v_uv) * u_ready_size;
#endif
#if defined(SOLID) || defined(DEPTH)        // nothing is seen through it
    const bool semi = false;
#else
    bool semi = (flags & 4) != 0;
#endif
    bool semi_pixel = semi;
    uint bit15 = (flags & 16) != 0 ? 1u : 0u;
    ivec3 c5;
    bool shade = true;
    float drawn = 1.0;
    float share15 = 0.0;
    ivec3 value;
#ifdef FULL
    vec3 tint = clamp(v_colour, 0.0, 255.0);
#else
    vec3 tint = clamp(floor(v_colour + 0.5), 0.0, 255.0);
#endif
    vec3 level = tint;
#ifndef SOLID
    if ((flags & 1) != 0)
#endif
    {
        vec4 sum = looked(vec2(0.0));
#ifdef SOLID
        vec3 t = sum.rgb * 31.875;
#else
        // The texels that are not drawn are 0 in all four: this is the colour by its share, and the share.
        bool with15 = v_how.w == 1;
        if (v_how.w == 2)
            with15 = looked(vec2(v_second, 0.0)).a * 2.0 >= sum.a;
#ifdef HOLES
        if (more != 0) {        // The edge is a pixel wide. What is seen through, as smoke, has none: it goes as the texels do.
            float steep = semi && with15 ? 1.0 : max(1.0 / max(max(step_uv.x, step_uv.y), 0.001), 1.0);
            drawn = clamp((sum.a - 0.5) * steep + 0.5, 0.0, 1.0);
            if (u_blend != 1)
                drawn = step(u_blend == 0 ? 0.5 : 0.98, drawn);
        } else
#endif
            drawn = step(0.5, sum.a);
        if (drawn <= 0.0)
            discard;
        vec3 t = sum.rgb * (31.875 / max(sum.a, 0.001));
        semi_pixel = semi && with15;
        bit15 |= with15 ? 1u : 0u;
        share15 = with15 ? 1.0 : 0.0;
#endif
        level = (flags & 2) != 0 ? t * 8.0 : t * tint * 0.0625;
#ifndef FULL
        level += 0.125;         // a look has 16 bits, and may be a trifle below the whole step that it stands for
#endif
    }
#ifndef SOLID
    else if (more != 0) {       // a glow, see GLOW_RIM; without a texture the place in it begins at 0.5 0.5
        highp vec2 from_middle = (v_uv * u_ready_size - 0.5) / 32.0;
        float falls = max(1.0 - dot(from_middle, from_middle), 0.0);
        level = tint * (falls * falls);
#ifndef FULL
        level = floor(level + 0.5);
#endif
    }
#endif
    value = ivec3(floor(level));
)";
const char *const LEAN_MAIN_FS = R"(
void main()
{
    over = dFdx(v_uv), down = dFdy(v_uv);
    float drawn = 1.0;
    vec3 level = clamp(v_colour, 0.0, 255.0);
    if ((v_how.x & 1) != 0) {
        vec4 sum = looked(vec2(0.0));
#ifdef HOLES
        if (v_how.y != 0) {
            vec2 step_uv = (abs(over) + abs(down)) * u_ready_size;
            float steep = v_lean.x != 0.0 ? 1.0 : max(1.0 / max(max(step_uv.x, step_uv.y), 0.001), 1.0);
            drawn = clamp((sum.a - 0.5) * steep + 0.5, 0.0, 1.0);
        } else
#endif
            drawn = step(0.5, sum.a);
        if (drawn <= 0.0)
            discard;
        vec3 t = sum.rgb * (31.875 / max(sum.a, 0.001));
        level = (v_how.x & 2) != 0 ? t * 8.0 : t * level * 0.0625;
    } else if (v_how.y != 0) {
        highp vec2 from_middle = (v_uv * u_ready_size - 0.5) / 32.0;
        float falls = max(1.0 - dot(from_middle, from_middle), 0.0);
        level *= falls * falls;
    }
#ifdef HAZE
    level = mix(min(level, vec3(255.0)), u_haze * v_lean.w, v_haze / 255.0);
#endif
    o_colour = vec4(min(level, vec3(248.0)) / 255.0 * v_lean.y * drawn, 1.0 - drawn * (1.0 - v_lean.z));
}
)";
const char *const DEPTH_END_FS = "    o_colour = vec4(0.0);\n}\n";      // in place of DRAW_END_FS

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
    uint w = texelFetch(u_raw, ivec2(gl_FragCoord.xy / float(u_scale)), 0).r;       // the middle of a pixel is never on a border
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
out vec2 v_wave;        // in periods of each: Television::use()
#elif !defined(MOVIE)
uniform vec4 u_source;
#endif
void main()
{
#ifdef TELEVISION
    v_wave = vec2(a_corner.x, 1.0 - a_corner.y) * u_share;
#endif
    v_at = vec2(a_corner.x, 1.0 - a_corner.y);
#if !defined(TELEVISION) && !defined(MOVIE)
    v_at = v_at * u_source.zw - 0.5;        // in the texture's pixels, from the middle of the picture's first one
#endif
    gl_Position = vec4(a_corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Sharp bilinear: texels keep their size and only the window's pixel on a border between two is mixed. At whole multiples it is nearest.
// MOVIE is for a picture of 24 bits, whose bytes it takes from VRAM. The other one is a single look, and runs for every pixel of the window: what is
// the same for all of them is reckoned before. WHOLE: the picture is all of the texture, and the chip itself takes nothing from beside that.
const char *const PRESENT_FS = R"(
precision highp float;
precision highp int;
precision highp usampler2D;
precision highp sampler2D;
#ifdef MOVIE
uniform usampler2D u_raw;
uniform ivec4 u_source;     // x, y, w, h: in VRAM, w in pixels of the display
#else
uniform sampler2D u_picture;
uniform vec4 u_source;      // x, y, w, h in the texture's pixels
uniform vec2 u_size;        // of the texture
uniform vec2 u_last;        // the last pixel of the picture
uniform vec4 u_place;       // of a pixel in the texture: its size, and where the first one's middle is
#endif
uniform vec4 u_sharp;       // pixels of the window for one of these, 1 at least, and what goes to it
in vec2 v_at;
#ifdef TELEVISION
uniform sampler2D u_waves;
uniform float u_shift;      // of red and blue
in vec2 v_wave;
#endif
out vec4 o_colour;

#ifdef MOVIE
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
#endif

#if defined(MOVIE) || !defined(TELEVISION)
vec3 shown(vec2 place)
{
#ifdef MOVIE
    vec2 size = vec2(u_source.zw);
    vec2 p = clamp(place * size - 0.5, vec2(0.0), size - 1.0);
#elif defined(WHOLE)
    vec2 p = place;
#else
    vec2 p = clamp(place, vec2(0.0), u_last);
#endif
    vec2 i = floor(p);
    vec2 f = clamp((p - i) * u_sharp.xy + u_sharp.zw, 0.0, 1.0);
#ifdef MOVIE
    ivec2 n = ivec2(i);
    vec3 top = mix(pixel(n), pixel(n + ivec2(1, 0)), f.x);
    vec3 bottom = mix(pixel(n + ivec2(0, 1)), pixel(n + ivec2(1, 1)), f.x);
    return mix(top, bottom, f.y);
#else
    vec3 c = texture(u_picture, (i + f) * u_place.xy + u_place.zw).rgb;
    return c * (255.0 / 248.0);     // stored as c * 8: 31 is to be white, and so is more
#endif
}
#endif

#ifdef TELEVISION
// As shown() for red, green and blue, each at its own place. They are on one line: what is reckoned for that is reckoned once.
vec3 three()
{
#ifdef MOVIE
    vec2 aside = vec2(u_shift, 0.0);
    return vec3(shown(v_at + aside).r, shown(v_at).g, shown(v_at - aside).b);
#else
    vec4 p = clamp(vec4(v_at.x + u_shift, v_at.x, v_at.x - u_shift, v_at.y) * u_source.zzzw, vec4(0.5), u_source.zzzw - 0.5) - 0.5;
    vec4 i = floor(p);
    vec4 f = clamp((p - i) * u_sharp.xxxy + u_sharp.zzzw, 0.0, 1.0);
    vec4 at = (i + (u_source.xxxy + 0.5) + f) / u_size.xxxy;
    vec3 c = vec3(texture(u_picture, at.xw).r, texture(u_picture, at.yw).g, texture(u_picture, at.zw).b);
    return clamp(c * (255.0 / 248.0), 0.0, 1.0);
#endif
}
#endif

void main()
{
#ifdef TELEVISION
    vec3 c = three();
    vec4 waves = texture(u_waves, v_wave);
    float wave = waves.r + waves.g - 1.0;
    o_colour = vec4(clamp(c + c * (1.0 - c) * wave * 2.0, 0.0, 1.0), 1.0);
#else
    o_colour = vec4(shown(v_at), 1.0);
#endif
}
)";

// ---- the backend -----------------------------------------------------------------

struct GlBackend : FastGles {
    bool no_snapshot = false;       // it was tried and there is no room for it

    GLuint picture = 0, snapshot = 0, raw = 0;
    GLuint picture_fbo = 0, snapshot_fbo = 0, raw_fbo = 0;
    // A program keeps its uniforms from picture to picture: what they are already is not sent again.
    struct Uniform {
        GLint at = -1;
        float is[3] = {};
        bool becomes(const float (&now)[3])
        {
            const bool other = at >= 0 && memcmp(is, now, sizeof is);
            memcpy(is, now, sizeof is);
            return other;
        }
        void set(int a) { if (becomes({float(a), 0, 0})) glUniform1i(at, a); }
        void set(float a) { if (becomes({a, 0, 0})) glUniform1f(at, a); }
        void set(float a, float b) { if (becomes({a, b, 0})) glUniform2f(at, a, b); }
        void set(float a, float b, float c) { if (becomes({a, b, c})) glUniform3f(at, a, b, c); }
    };
    struct Program {
        GLuint id = 0;
        Uniform blend, pass, check, squeeze, haze, origin, ready_size, back;
    } programs[LOOKS], solid_programs[LOOKS];       // by Look; ANY has none
    Program depth_program;                  // for what is READY and only gives its depth
    Program lean_program;                   // for what is READY and not mixed
    GLuint to_raw_program = 0, to_picture_program = 0;
    struct Present {
        GLuint id = 0;
        GLint source = -1, size = -1, sharp = -1, share = -1, shift = -1, last = -1, place = -1;
    } presents[3];                          // 1: a movie; 2: the picture is all of its texture
    // Taken in turn, a set for each submit(): the places, the numbers, and the corners that are not kept
    GLuint streams[3] = {}, orders[3] = {}, loose_buffers[3] = {}, quad_vao = 0, quad_buffer = 0;
    GLuint vaos[3][2] = {};                 // with the corners that are kept, and with the others
    unsigned stream_at = 0;
    GLint raw_rect = -1, raw_size = -1, raw_scale = -1;
    GLint pic_rect = -1, pic_size = -1, pic_scale = -1;

    using Waiting = Pile<Batch>;             // only the numbers: the corners are in `kept` and `loose`
    Waiting rest, solids;                   // all in the game's order, and before them the solid ones, see Depth
    Waiting fronts, gathered;               // numbers of vertices of `rest`: those of its primitives that hide others, see Layer
    bool front_open = false;                // the last primitive is one, from there on, with that look
    Look front_look = ANY;
    size_t front_from = 0;
    Waiting *pile = &rest;                  // for the primitive that is being made
    std::vector<uint16_t> order;            // for the chip; the other one if there are more vertices than 16 bits can say
    std::vector<uint32_t> large_order;
    bool many = false;
    size_t in_order() const { return many ? large_order.size() : order.size(); }
    uint32_t number_at(size_t i) const { return many ? large_order[i] : order[i]; }

    // The corners. Those of a picture that will be shown again stay on the chip: they are sent when it is shown first, and never written to after
    // that, as Mali waits for all that looks at a buffer before it lets anybody write there. When it is shown again only the places are new, and
    // what it had not then: what comes in from the side, and what is cut off near the camera. Those are few, the loose ones, in a buffer of their
    // own for each time. Their numbers are below LOOSE and those of the kept ones from there on, so the places can be in one buffer, and
    // the triangles stay in the game's order: a draw is only parted where it goes from one kind to the other. A picture that is not shown
    // again has all its corners among the kept ones, from 0 on, and none loose.
    struct Kept {
        static constexpr size_t LOOSE = 16384, MOST_LOOSE = LOOSE - 4200;       // a line of 1023 points still fits
        // Numbers. With the far places four times as far a picture has up to 60000 corners, and one that does not fit is sent anew each time.
        static constexpr size_t MOST = 200000;
        static constexpr size_t MOST_RUNS = 48;     // more draws than that are not worth it: all are sent again
        Row<Vertex> corners;
        Row<Place> places;
        size_t from = 0;                    // the first one's number
        size_t sent = 0;                    // so many are on the chip
        size_t low = ~size_t(0), high = 0;  // which places this submit() wants
        uint32_t show = 0, round = 0;       // GpuMemory::show, and the number of this lot
        bool filling = true;                // what is new goes here and not to the loose ones
        size_t runs = 0, others = 0;        // of the last submit(): how often it changed between the two, and how many were loose
    } kept;
    Row<Vertex> loose;
    Row<Place> loose_places;
    std::vector<size_t> runs;               // where in `order` it goes from one kind to the other
    GLuint kept_buffers[3] = {};
    unsigned kept_at = 0;
    int looks_at[3] = {-1, -1, -1};         // which of these vaos[n][0] has
    GpuMemo *pieces = nullptr;              // of a quad that is drawn as two triangles, and which one it is
    int piece = 0;
    size_t half = 0;                        // so many corners are kept if the second one comes right after the first, else 0; see cover()
    // For again(): how a primitive went into the piles, for all that do so alike. GpuPlan::state is one's number.
    struct Way {
        State want;
        GpuStyle style;
        bool asked;             // it was asked for as a solid one: only its outline counts for the depths
        WayKey key;             // of what begin() was given
    };
    std::vector<Way> all_ways;
    State way_now;              // of the last begin()
    bool asked_now = false;
    uint32_t era = 0, era_round = 0, era_news = 0, era_moves = 0;       // what is said by a GpuPlan of this era holds as long as the others are the same
    bool era_merge = false;
    int going = -1;             // the way that is open, if the last primitive was one of those and nothing has come between
    // The same for those without true depth: what the last one asked for. One that asks for the same goes where that went, wherever in its clip it is.
    struct Before {
        State want;
        bool holds = false, solid = false, sky = false, merge = false;      // solid: it was asked for as one; `want` has how it went
    } before;
    std::vector<Box> boxes;         // of the primitives in an open SUB_TEXTURED batch: they must not overlap
    Cells dirty;                    // the picture side is newer there. As fine as `drawn`: the game may keep a CLUT right below a picture
    // What the game uploads stays in vram till somebody looks: it comes in hundreds of small pieces, and each would have the chip change its target.
    Cells missing;                  // the picture side has not got it yet
    Cells raw_old;                  // nor has the texture side; where nothing is missing it is so only since create(), see there
    uint32_t soiled = 0;            // goes up when `dirty` gets a cell more
    // What clean_texture() found clean lately. It is so as long as vram has nothing new (`news`) and `dirty` nothing more.
    struct Cleaned {
        uint64_t key = 0;
        uint32_t part = 0, news = 0, soiled = 0;
    };
    static constexpr size_t CLEANED = 1024;     // a power of 2
    std::vector<Cleaned> cleaned = std::vector<Cleaned>(CLEANED);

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

    // The bound vertex array has its corners in the bound buffer.
    static void corners_from_here()
    {
        const auto at = [](size_t offset) { return reinterpret_cast<const void *>(offset); };
        glVertexAttribIPointer(1, 4, GL_SHORT, sizeof(Vertex), at(offsetof(Vertex, p01)));
        glVertexAttribIPointer(2, 4, GL_SHORT, sizeof(Vertex), at(offsetof(Vertex, p2clut)));
        const size_t bytes[7] = {offsetof(Vertex, c0),   offsetof(Vertex, c1),      offsetof(Vertex, c2),
                                 offsetof(Vertex, uv01), offsetof(Vertex, uv2page), offsetof(Vertex, window), offsetof(Vertex, haze)};
        for (int i = 0; i < 7; i++)
            glVertexAttribIPointer(GLuint(3 + i), 4, GL_UNSIGNED_BYTE, sizeof(Vertex), at(bytes[i]));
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

        gles_clears.find();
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
        several = better.soft_edges ? Multisample::find() : Multisample();
        if (several.attach && several.works())
            smooth_fbo = several.framebuffer(picture);
        if (!gl_ok("making the picture for smooth edges")) {
            glDeleteFramebuffers(1, &smooth_fbo);
            smooth_fbo = 0;
        }
        find_hidden();
        if (better.soft_textures && g_true_depth)       // it is only for textures of the world with exact points
            make_readies(READY_SMALL);
        gpu_gles_is = {better.full_colour, better.soft_textures, smooth_fbo != 0};
        port_log("gpu_gles: scale %d%s%s%s%s", scale, better.full_colour ? ", full colour" : "", better.soft_textures ? ", smooth textures" : "",
                 smooth_fbo ? ", smooth edges" : better.soft_edges ? ", smooth edges are not possible" : "", better.television ? ", as an old television" : "");
        const std::string head = std::string("#version 300 es\n") + (better.full_colour ? "#define FULL\n" : "") + (better.soft_textures ? "#define SOFT\n" : "") +
                                 (smooth_fbo ? "#define EDGES\n" : "") + (better.haze ? "#define HAZE\n" : "") + (better.soft_holes ? "#define HOLES\n" : "");
        std::string draw_fs = std::string(DRAW_FS) + DRAW_END_FS;
        draw_fs.replace(draw_fs.find("SHARP_HERE"), strlen("SHARP_HERE"), SHARP_GLSL);
        const auto draw_program = [&](Program &p, int look, bool solid, bool depth = false, bool lean = false) {
            const std::string h = head + (depth ? "#define DEPTH\n" : lean ? "#define LEAN\n" : !solid ? "" : g_true_depth ? "#define SOLID\n" : "#define SOLID\n#define WHOLE\n");
            p.id = look == READY ? gles_program((h + with_back(READY_VS)).c_str(), (h + READY_FS + (lean ? std::string(LEAN_MAIN_FS) : std::string(READY_MAIN_FS) + (depth ? DEPTH_END_FS : DRAW_END_FS))).c_str(), solid ? "solid, ready" : depth ? "depth" : lean ? "lean" : "draw what is ready")
                                 : gles_program((h + with_back(DRAW_VS)).c_str(), (h + (look == SHARPENED ? "#define SHARP\n" : "") + draw_fs).c_str(), solid ? "solid" : "draw");
            if (!p.id)
                return false;
            const auto uniform = [&](const char *name) { return glGetUniformLocation(p.id, name); };
            glUseProgram(p.id);
            p.squeeze.at = uniform("u_squeeze"), p.origin.at = uniform("u_origin"), p.haze.at = uniform("u_haze"), p.ready_size.at = uniform("u_ready_size");
            p.pass.at = uniform("u_pass"), p.check.at = uniform("u_check"), p.blend.at = uniform("u_blend"), p.back.at = uniform("u_back");
            glUniform1i(uniform("u_raw"), 0);
            glUniform1i(uniform("u_snapshot"), 1);
            glUniform1i(uniform("u_ready"), 2);
            glUniform2f(uniform("u_size"), float(VRAM_W * scale), float(VRAM_H * scale));
            glUniform1i(uniform("u_scale"), scale);
            return true;
        };
        for (int look = PLAIN; look < LOOKS; look++) {
            if ((look == SHARPENED && !better.sharp) || (look == READY && !readies))
                continue;                   // nothing asks for it
            if (!draw_program(programs[look], look, false))
                return false;
        }
        if (better.full_colour && readies && !draw_program(lean_program, READY, false, false, true))
            lean_program.id = 0;            // the other one does for all
        const int solid_look = readies && g_true_depth ? READY : PLAIN;
        if (hidden.on && !draw_program(solid_programs[solid_look], solid_look, true))
            hidden.on = false;              // all is painted then
        if (hidden.on && readies && g_true_depth && !draw_program(depth_program, READY, false, true))
            hidden.on = false;
        to_raw_program = gles_program(QUAD_VS, TO_RAW_FS, "to_raw");
        to_picture_program = gles_program(QUAD_VS, TO_PICTURE_FS, "to_picture");
        if (!to_raw_program || !to_picture_program)
            return false;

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

        for (Present &p : presents) {
            const std::string head = std::string("#version 300 es\n") + (better.television ? "#define TELEVISION\n" : "") + (&p == &presents[1] ? "#define MOVIE\n" : "") +
                                     (&p == &presents[2] ? "#define WHOLE\n" : "");
            if (&p == &presents[2] && better.television)
                break;                      // the first one does
            p.id = gles_program((head + PRESENT_VS).c_str(), (head + PRESENT_FS).c_str(), "present");
            if (!p.id)
                return false;
            glUseProgram(p.id);
            p.source = glGetUniformLocation(p.id, "u_source");
            p.size = glGetUniformLocation(p.id, "u_size");
            p.sharp = glGetUniformLocation(p.id, "u_sharp");
            p.last = glGetUniformLocation(p.id, "u_last");
            p.place = glGetUniformLocation(p.id, "u_place");
            p.share = glGetUniformLocation(p.id, "u_share");
            p.shift = glGetUniformLocation(p.id, "u_shift");
            glUniform1i(glGetUniformLocation(p.id, "u_picture"), 0);
            glUniform1i(glGetUniformLocation(p.id, "u_raw"), 1);
            glUniform1i(glGetUniformLocation(p.id, "u_waves"), 2);
        }

        glGenVertexArrays(1, &quad_vao);
        glGenBuffers(1, &quad_buffer);
        glBindVertexArray(quad_vao);
        glBindBuffer(GL_ARRAY_BUFFER, quad_buffer);
        const float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
        glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glGenVertexArrays(6, vaos[0]);
        glGenBuffers(3, streams);
        glGenBuffers(3, orders);
        glGenBuffers(3, loose_buffers);
        glGenBuffers(3, kept_buffers);
        for (int n = 0; n < 3; n++) {
            for (int other = 0; other < 2; other++) {
                glBindVertexArray(vaos[n][other]);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, orders[n]);
                glBindBuffer(GL_ARRAY_BUFFER, streams[n]);
                for (GLuint i = 0; i <= 9; i++)
                    glEnableVertexAttribArray(i);
                glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Place), nullptr);
                glBindBuffer(GL_ARRAY_BUFFER, other ? loose_buffers[n] : kept_buffers[0]);
                corners_from_here();
            }
            looks_at[n] = 0;
        }

        // Everything black, on both sides.
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, picture_fbo);
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glClearColor(0, 0, 0, 0);
        gles_clears(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, raw_fbo);
        const GLuint zero[4] = {0, 0, 0, 0};
        glClearBufferuiv(GL_COLOR, 0, zero);
        dirty = Cells();
        start_anew();
        missing = raw_old = Cells();
        if (gles_clears.program)            // all of it comes from vram
            memset(raw_old.line, 0xFF, sizeof raw_old.line);
        rest.clear(), solids.clear(), fronts.clear();
        loose.clear(), loose_places.clear();
        forget_corners();
        boxes.clear();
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
            glDeleteVertexArrays(6, vaos[0]);
            glDeleteVertexArrays(1, &quad_vao);
            glDeleteBuffers(3, streams);
            glDeleteBuffers(3, orders);
            glDeleteBuffers(3, loose_buffers);
            glDeleteBuffers(3, kept_buffers);
            glDeleteProgram(depth_program.id);
            glDeleteProgram(lean_program.id);
            for (const Program &p : solid_programs)
                glDeleteProgram(p.id);
            glDeleteBuffers(1, &quad_buffer);
            for (const Program &p : programs)
                glDeleteProgram(p.id);
            glDeleteProgram(to_raw_program);
            glDeleteProgram(to_picture_program);
            for (const Present &p : presents)
                glDeleteProgram(p.id);
        }
        television.destroy(context_alive);
        enlarged.destroy(context_alive);
        plate.destroy(context_alive);
        drop_all(context_alive);
        no_snapshot = false;
        picture = snapshot = raw = smooth_fbo = picture_fbo = snapshot_fbo = raw_fbo = 0;
        for (Program &p : programs)
            p = Program();
        for (Present &p : presents)
            p = Present();
        to_raw_program = to_picture_program = 0;
        quad_vao = quad_buffer = 0;
        memset(vaos, 0, sizeof vaos);
        memset(streams, 0, sizeof streams);
        memset(orders, 0, sizeof orders);
        memset(loose_buffers, 0, sizeof loose_buffers);
        memset(kept_buffers, 0, sizeof kept_buffers);
        depth_program = lean_program = Program();
        for (Program &p : solid_programs)
            p = Program();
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

    // ---- for gles_fast.h --------------------------------------------------------
    void plain() override { common(); }
    GLuint stage_texture(int w, int h) override
    {
        const GLuint t = texture(GL_RGBA8, w, h, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);        // present() may look beside it, see WHOLE there
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return t;
    }
    void whole_drawn(const Box &b) override
    {
        for (int y = b.y0; y < b.y1; y++) {
            missing.line[y] &= ~touched(b.x0, b.x1);
            raw_old.line[y] &= ~touched(b.x0, b.x1);
        }
        mark_dirty(b);
        // A picture begins, and nothing waits. Later what is new could only get there after all that waits is drawn, and the depths of the view would be lost.
        // The polygons whose textures are made ready do not look there.
        if (!readies || !g_true_depth)
            want_raw({0, 0, VRAM_W, VRAM_H});
    }
    bool fetch(const Box &b, bool) override { return !drawn.any(b); }       // what was drawn stays on the chip, and the shader that mixes for itself looks at it there
    void from_stage(const Stage &s) override { blit(s.fbo, 0, 0, picture_fbo, s.area.x0, s.area.y0, s.area); }
    void to_stage_from_picture(const Stage &s) override { blit(picture_fbo, s.area.x0, s.area.y0, s.fbo, 0, 0, s.area); }
    void blit(GLuint from, int from_x, int from_y, GLuint to, int x, int y, const Box &size) const
    {
        const int w = size.x1 - size.x0, h = size.y1 - size.y0, k = scale;
        common();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, to);
        glBlitFramebuffer(from_x * k, from_y * k, (from_x + w) * k, (from_y + h) * k, x * k, y * k, (x + w) * k, (y + h) * k, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    // ---- the batches ---------------------------------------------------------------
    void close()
    {
        rest.close();
        boxes.clear();
    }

    // Draws all that waits, in one go: the vertices are handed over once, and the picture stays the target.
    void submit() override
    {
        going = -1, before.holds = false;
        take_front();
        close();
        solids.close(), fronts.close();
        if (rest.batches.empty() && solids.batches.empty())
            return;
        if (gpu_gles_before_draws)
            gpu_gles_before_draws();
        Lap time;
        common();
        bind(2, readies);
        bind(1, snapshot);
        bind(0, raw);
        gather(fronts, gathered, [](const State &s) { return s.look; }, [&](uint32_t number) { return number < kept.from; });
        many = kept.from + kept.corners.size() > 65535;
        if (many)
            order_of(solids, turned(solids), rest, fronts, large_order);
        else
            order_of(solids, turned(solids), rest, fronts, order);
        find_runs();
        gpu_gles_times.order += time.lap();
        const unsigned n = stream_at++ % 3;
        send(n);
        gpu_gles_times.send += time.lap();
        int on = -2;
        const auto target = [&](const State &s) {
            if (s.stage == on)
                return;
            if (on >= 0)
                leave_stage(stages[on]);
            on = s.stage;
            if (on >= 0) {
                to_stage(stages[on]);
            } else {
                to_picture();
                glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
            }
            glEnable(GL_SCISSOR_TEST);
        };
        GLuint used = 0;                // the program and the scissor that are set
        Box cut_to = {0, 0, 0, 0};
        // The target and the clip; false if nothing of the batch can be seen.
        const auto clip_to = [&](const State &s, GLuint program, Uniform &squeeze) {
            target(s);
            const Box &c = s.clip;
            const Box all = on >= 0 ? stages[on].area : Box{0, 0, VRAM_W, VRAM_H};
            const float left = s.still * float(scale) * (1 - s.width);
            const Box clip = Box{int(lroundf(float(c.x0 * scale) * s.width + left)), c.y0 * scale, int(lroundf(float(c.x1 * scale) * s.width + left)),
                                 c.y1 * scale}.cut({all.x0 * scale, all.y0 * scale, all.x1 * scale, all.y1 * scale});
            if (clip.empty())
                return false;
            const Box place = {clip.x0 - all.x0 * scale, clip.y0 - all.y0 * scale, clip.x1 - clip.x0, clip.y1 - clip.y0};
            if (!same(place, cut_to))
                cut_to = place, glScissor(place.x0, place.y0, place.x1, place.y1);
            if (program != used)
                glUseProgram(used = program);
            squeeze.set(s.width, left);
            return true;
        };
        Uniform cover_place = {cover_squeeze, {}};
        const auto cover = [&](const State &s) { return clip_to(s, cover_program, cover_place); };
        const auto ready_for = [&](const State &s, bool depth = false) -> Program * {
            const bool lean = lean_program.id && !s.mixed && (s.look == READY ? s.kind == ADD_TEXTURED : s.look == ANY && g_true_depth && s.kind <= ADD_FLAT);
            Program &p = depth && s.look == READY ? depth_program : s.solid || s.whole ? solid_programs[s.look] : lean ? lean_program : programs[s.look != ANY ? s.look : readies && g_true_depth ? READY : PLAIN];
            if (!clip_to(s, p.id, p.squeeze))
                return nullptr;
            const Box all = on >= 0 ? stages[on].area : Box{0, 0, VRAM_W, VRAM_H};
            p.origin.set(float(all.x0 * scale), float(all.y0 * scale));
            p.check.set(int(s.check));
            p.ready_size.set(float(ready_size));
            p.haze.set(float(s.haze >> 16 & 255), float(s.haze >> 8 & 255), float(s.haze & 255));
            return &p;
        };
        int bound = -1;
        const auto draw = [&](size_t first, size_t count) {
            const size_t end = first + count;
            auto next = std::upper_bound(runs.begin(), runs.end(), first);
            while (first < end) {
                const size_t to = next == runs.end() ? end : std::min(*next++, end);
                const int other = kept.from && number_at(first) < kept.from;
                if (other != bound)
                    glBindVertexArray(vaos[n][other]), bound = other;
                gpu_gles_work.batches++;
                glDrawElements(GL_TRIANGLES, GLsizei(to - first), many ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, reinterpret_cast<const void *>(first * (many ? 4 : 2)));
                first = to;
            }
        };
        draw_layers(solids, rest, fronts, target, ready_for, cover, draw,
            [&](const Batch &b, size_t first) {
                const State &s = b.state;
                Program *const p = ready_for(s);
                if (p && s.whole)
                    draw(first, b.count);
                else if (p)
                    draw_kind(s.kind, s.mask_pass, [&](int pass, bool blended) {
                        p->pass.set(pass), p->blend.set(int(blended));
                        draw(first, b.count);
                    });
            },
            [&](const Batch &b, size_t first) {
                if (b.state.look == ANY) {
                    if (cover(b.state))
                        draw(first, b.count);
                } else if (Program *p = ready_for(b.state, true)) {
                    p->pass.set(0), p->blend.set(2), p->back.set(hidden.front());
                    draw(first, b.count);
                    if (p != &depth_program)            // that one has it always
                        p->back.set(0.0f);
                }
            });
        if (on >= 0)
            leave_stage(stages[on]);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        rest.clear(), solids.clear(), fronts.clear();
        kept.others = loose.size(), kept.runs = runs.size();
        kept.low = ~size_t(0), kept.high = 0;
        loose.clear(), loose_places.clear();
        number = 0;
        gpu_gles_times.draw += time.lap();
    }

    // ---- the corners ---------------------------------------------------------------
    void forget_corners()
    {
        kept.corners.clear(), kept.places.clear();
        kept.sent = kept.runs = kept.others = 0;
        kept.low = ~size_t(0), kept.high = 0;
        if (!++kept.round)
            kept.round = 1;
        kept.show = memory.show;
        kept.from = kept.show ? Kept::LOOSE : 0;
        kept.filling = true;
    }
    bool stay_corners() const { return kept.show && kept.show == memory.show && kept.runs <= Kept::MOST_RUNS && kept.others < Kept::MOST_LOOSE && !corners_full(); }
    // Nothing waits, and something will.
    void start_corners()
    {
        if (!stay_corners())
            forget_corners();
        else
            kept.filling = memory.first;
    }
    bool corners_full() const { return kept.from + kept.corners.size() >= Kept::MOST; }

    // Whether they are drawn now or not. Who comes next in the picture is told where they are.
    size_t keep(const Vertex *made, int count)
    {
        const size_t first = kept.corners.size();
        memcpy(kept.corners.more(size_t(count)), made, size_t(count) * sizeof(Vertex));
        kept.places.more(size_t(count));
        if (GpuMemo *memo = memory.place ? memory.place : pieces)
            memo->round[piece] = kept.round, memo->first[piece] = uint32_t(first), memo->count[piece] = uint8_t(count);
        return first;
    }
    Place *kept_ones(size_t first, int count)
    {
        kept.low = std::min(kept.low, first), kept.high = std::max(kept.high, first + size_t(count));
        pile->numbers(uint32_t(kept.from + first), count);
        return kept.places.at + first;
    }
    bool has_kept(const GpuMemo *memo, int count) const { return memo && memo->round[piece] == kept.round && memo->count[piece] == count; }
    // Whether put() would keep them as new ones: then they can be made right there, by new_ones() and keep_new().
    bool keeps_new(const GpuMemo *memo, int count) const { return !memory.check && (!kept.show || kept.filling) && !has_kept(memo, count); }
    Vertex *new_ones(int count) { return kept.corners.more(size_t(count)); }
    Place *keep_new(GpuMemo *memo, int count)
    {
        const size_t first = kept.corners.size() - size_t(count);
        kept.places.more(size_t(count));
        if (memo)
            memo->round[piece] = kept.round, memo->first[piece] = uint32_t(first), memo->count[piece] = uint8_t(count);
        gpu_gles_times.made += unsigned(count);
        return kept_ones(first, count);
    }
    // Puts a primitive's corners into `pile`. Where they are is for the caller to say.
    Place *put(const Vertex *made, int count)
    {
        GpuMemo *const memo = memory.place ? memory.place : pieces;
        if (has_kept(memo, count) && !memcmp(kept.corners.at + memo->first[piece], made, size_t(count) * sizeof(Vertex))) {
            gpu_gles_times.again += unsigned(count);
            return kept_ones(memo->first[piece], count);
        }
        if (memo)
            memo->round[piece] = 0;
        gpu_gles_times.made += unsigned(count);
        if (!kept.show || kept.filling || loose.size() >= Kept::MOST_LOOSE)
            return kept_ones(keep(made, count), count);
        pile->numbers(uint32_t(loose.size()), count);
        memcpy(loose.more(size_t(count)), made, size_t(count) * sizeof(Vertex));
        return loose_places.more(size_t(count));
    }

    void find_runs()
    {
        runs.clear();
        if (!kept.from || !loose.size())
            return;
        bool was = number_at(0) < kept.from;
        for (size_t i = 3, all = in_order(); i < all; i += 3)       // a triangle is of one kind
            if (const bool is = number_at(i) < kept.from; is != was)
                runs.push_back(i), was = is;
        gpu_gles_times.runs += unsigned(runs.size());
    }

    // New storage each time for what is written, and buffers in turn: no driver has to wait for what is being drawn.
    void send(unsigned n)
    {
        const size_t all = kept.corners.size();
        if (all > kept.sent) {
            kept_at = (kept_at + 1) % 3;
            glBindBuffer(GL_ARRAY_BUFFER, kept_buffers[kept_at]);
            if (kept.from) {            // the numbers before the first one belong to the loose ones: nothing is there
                glBufferData(GL_ARRAY_BUFFER, GLsizeiptr((kept.from + all) * sizeof(Vertex)), nullptr, GL_STATIC_DRAW);
                glBufferSubData(GL_ARRAY_BUFFER, GLintptr(kept.from * sizeof(Vertex)), GLsizeiptr(all * sizeof(Vertex)), kept.corners.at);
            } else {
                glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(all * sizeof(Vertex)), kept.corners.at, GL_STREAM_DRAW);
            }
            kept.sent = all;
            gpu_gles_times.corners += unsigned(all * sizeof(Vertex));
        }
        if (loose.size()) {
            glBindBuffer(GL_ARRAY_BUFFER, loose_buffers[n]);
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(loose.size() * sizeof(Vertex)), loose.at, GL_STREAM_DRAW);
            gpu_gles_times.corners += unsigned(loose.size() * sizeof(Vertex));
        }
        glBindVertexArray(vaos[n][0]);
        if (looks_at[n] != int(kept_at)) {
            glBindBuffer(GL_ARRAY_BUFFER, kept_buffers[kept_at]);
            corners_from_here();
            looks_at[n] = int(kept_at);
        }
        const size_t numbers = in_order() * (many ? 4 : 2);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(numbers), many ? static_cast<const void *>(large_order.data()) : order.data(), GL_STREAM_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, streams[n]);
        const size_t low = std::min(kept.low, kept.high), one = sizeof(Place);
        if (!kept.from && !low) {
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(kept.high * one), kept.places.at, GL_STREAM_DRAW);
        } else {
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr((kept.from + kept.high) * one), nullptr, GL_STREAM_DRAW);
            if (loose.size())
                glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(loose.size() * one), loose_places.at);
            if (kept.high > low)
                glBufferSubData(GL_ARRAY_BUFFER, GLintptr((kept.from + low) * one), GLsizeiptr((kept.high - low) * one), kept.places.at + low);
        }
        gpu_gles_times.places += unsigned((loose.size() + kept.high - low) * one), gpu_gles_times.numbers += unsigned(numbers);
    }

    // ---- the two sides --------------------------------------------------------------
    void mark_dirty(const Box &b)
    {
        const uint64_t all = touched(b.x0, b.x1);
        uint64_t more = 0;
        for (int y = b.y0; y < b.y1; y++)
            more |= all & ~dirty.line[y], dirty.line[y] |= all;
        soiled += more != 0;
    }

    bool is_dirty(int x, int y, int w, int h) const
    {
        bool found = false;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) { found = found || dirty.any({px, py, px + pw, py + ph}); });
        return found;
    }

    // What is only in vram goes to the texture side.
    void want_raw(const Box &b)
    {
        if (!raw_old.any(b))
            return;
        submit();                   // what waits may look at what was there
        bind(0, raw);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, VRAM_W);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        raw_old.take(b, [&](const Box &part) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, part.x0, part.y0, part.x1 - part.x0, part.y1 - part.y0, GL_RED_INTEGER, GL_UNSIGNED_SHORT,
                            &vram[size_t(part.y0) * VRAM_W + part.x0]);
        });
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }

    // And from there to the picture side.
    void into_picture(const Box &b) override
    {
        if (!missing.any(b))
            return;
        std::vector<Box> all;
        missing.take(b, [&](const Box &part) { all.push_back(part); });
        for (const Box &part : all)
            want_raw(part);
        to_picture_side(all);
    }

    void to_picture_side(const std::vector<Box> &all)
    {
        submit();
        common();
        to_picture();
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glUseProgram(to_picture_program);
        bind(0, raw);
        glBindVertexArray(quad_vao);
        for (const Box &b : all) {
            glUniform4f(pic_rect, float(b.x0 * scale), float(b.y0 * scale), float((b.x1 - b.x0) * scale), float((b.y1 - b.y0) * scale));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }

    // Both sides are the same after that, and vram has it too: textures can be made ready from anywhere, till the race draws over them.
    void take_back() override
    {
        const Box all = {0, 0, VRAM_W, VRAM_H};
        if (!drawn.any(all))
            return;
        read(0, 0, VRAM_W, VRAM_H, vram.data());
        drawn.take(all, [](const Box &) {});
        written(all);
    }

    // Brings the texture side up to date in an area. What waits in the batch is drawn first: it is part of what has to be there.
    void clean(int x, int y, int w, int h)
    {
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) { want_raw({px, py, px + pw, py + ph}); });
        if (!is_dirty(x, y, w, h))
            return;
        gpu_gles_work.turns++;
        std::vector<Box> all;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            const Box cells = {px & ~15, py, (px + pw + 15) & ~15, py + ph};        // they are converted whole
            land_at(cells);
            into_picture(cells);
            dirty.take(cells, [&](const Box &part) { all.push_back(part); });
        });
        submit();
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, raw_fbo);
        glViewport(0, 0, VRAM_W, VRAM_H);
        glUseProgram(to_raw_program);
        bind(0, picture);
        glBindVertexArray(quad_vao);
        for (const Box &b : all) {
            glUniform4f(raw_rect, float(b.x0), float(b.y0), float(b.x1 - b.x0), float(b.y1 - b.y0));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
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
    // The numbers of the last primitive go to `fronts` as well, if it hides what is behind it.
    void take_front()
    {
        if (!front_open)
            return;
        front_open = false;
        const size_t n = rest.order.size() - front_from;
        if (!n)
            return;
        State s = rest.batches.back().state;
        s.look = front_look, s.whole = false;
        // Those of all parts of a view are drawn before anything of it is painted: they go on from one part to the next.
        const bool fits = fronts.batches.size() > layers.back().fronts && fronts.batches.back().state.look == s.look;
        if (!fits) {
            fronts.close();
            fronts.batches.push_back({s, fronts.order.size(), 0});
        }
        fronts.is_open = true;
        memcpy(fronts.order.more(n), rest.order.at + front_from, n * sizeof *rest.order.at);
    }

    // Makes the batch ready for a primitive that may write the pixels of `area`; false if it can write none. exact: it has exact points
    bool begin(const GpuStyle &s, Box area, Look look, uint32_t haze = 0, bool solid = false, bool exact = false, bool mixed = false)
    {
        Box clip = clip_of(s);
        area = area.cut(clip);
        const Kind kind = kind_in_part(s, merge);
        if (const State &w = before.want; before.holds && !area.empty() && !exact && w.kind == kind && w.look == look && w.haze == haze && !s.set_mask && !s.check_mask &&
            before.solid == solid && before.sky == s.sky && before.merge == merge && same(w.clip, clip) && w.width == width && w.still == still &&
            (w.solid ? solids.is_open : rest.is_open) && (solids.order.size() || rest.order.size()) && number < Depth::MOST && kept.show == memory.show && !corners_full()) {
            if (w.solid && !(halved() && way_now.solid))        // as in open()
                number++;
            depth_now = depth_without(s.sky, w.solid);
            return true;
        }
        going = -1, before.holds = false;
        take_front();
        if (area.empty())
            return false;

        State want;
        want.clip = clip;
        want.haze = haze;
        want.width = width, want.still = still;
        area = squeezed(area);          // from here on where it comes to
        want.look = look, want.mixed = mixed || s.set_mask;
        want.check = s.check_mask && have_snapshot();
        if (want.check)
            land_at(area);          // the snapshot is of the picture
        else
            want.stage = stage_of(area);
        if (want.stage < 0 && !area.empty()) {
            into_picture(area);
            draws_in(area);
        }
        want.kind = kind;
        want.mask_pass = s.semi && s.set_mask;
        if (s.set_mask || s.check_mask)
            stop_merging("the mask");
        bool overlaps = false;
        if (want.kind == SUB_TEXTURED)
            for (const Box &b : boxes)
                overlaps = overlaps || b.meets(area);
        const bool deep = want.stage >= 0 && stages[want.stage].depth;
        want.solid = solid && deep && merge && (g_skip_hidden || g_true_depth);            // bit 15 is lost, as with all that is merged
        if (s.check_mask || no_room(want.stage))
            submit();
        if (!rest.order.size() && !solids.order.size())
            start_corners();
        if (want.check)
            take_snapshot(area);
        open(want, s, look, solid, exact, overlaps);
        pending = want.stage < 0 ? area : Box{0, 0, 0, 0};      // a stage is marked as a whole
        if (want.kind == SUB_TEXTURED && !want.solid)
            boxes.push_back(area);
        way_now = want, asked_now = solid;
        if (!exact && deep && !in_view() && want.kind != SUB_TEXTURED && !s.set_mask && !s.check_mask) {
            const Box all = squeezed(clip);
            before.holds = FastGles::holds(stages[want.stage].area, all) && !(want.stage && stages[0].live && stages[0].area.meets(all));
            before.want = want, before.solid = solid, before.sky = s.sky, before.merge = merge;
        }
        return true;
    }

    Box squeezed(Box area) const
    {
        if (width != 1) {
            area.x0 = std::max(int(floorf(still + (float(area.x0) - still) * width)), 0);
            area.x1 = std::min(int(ceilf(still + (float(area.x1) - still) * width)), VRAM_W);
        }
        return area;
    }
    // Whether what waits has to be drawn before something for this target can wait, too. The depths last as long as the target does not change.
    bool no_room(int stage) const
    {
        const bool deep = stage >= 0 && stages[stage].depth;
        const auto elsewhere = [&](const Waiting &p) {
            return !p.batches.empty() && p.batches.back().state.stage != stage && (deep || (p.batches.back().state.stage >= 0 && stages[p.batches.back().state.stage].depth));
        };
        return corners_full() || kept.show != memory.show || number >= Depth::MOST || elsewhere(rest) || elsewhere(solids);
    }

    static constexpr size_t FEW_WHOLE = 90;     // numbers
    // The batch for a primitive, an open one or a new one. want.solid may become false.
    void open(State &want, const GpuStyle &s, Look look, bool solid, bool exact, bool overlaps)
    {
        const bool deep = want.stage >= 0 && stages[want.stage].depth, as_solid = want.solid;
        real = false;
        if (deep)
            want.solid = into_layer(s, exact, want.solid, want.clip, want.width, want.still, solids, rest, fronts, [&] { close(), solids.close(), fronts.close(); });
        want.whole = as_solid && !want.solid && in_view();
        pile = want.solid ? &solids : &rest;
        if (want.solid && !in_view() && !(halved() && way_now.solid))
            number++;
        depth_now = deep ? depth_without(s.sky, want.solid) : 0;
        front_open = real && !s.semi && !want.solid, front_look = solid ? ANY : look, front_from = rest.order.size();
        if (want.solid) {
            if (!solids.is_open || !want.like(solids.batches.back().state) || solids.batches.back().state.look != want.look || !join_haze(solids.batches.back().state.haze, want.haze)) {
                solids.close();
                solids.batches.push_back({want, solids.order.size(), 0});
                solids.is_open = true;
            }
            return;
        }
        // Of the sky there are many pixels; the few polygons of a car that come before a wheel are not worth a draw.
        if (!rest.is_open || overlaps || !want.like(rest.batches.back().state) ||
            (rest.batches.back().state.whole && !want.whole && (s.sky || rest.order.size() - rest.batches.back().first >= FEW_WHOLE)) || !join_look(rest.batches.back().state.look, want.look) ||
            !join(rest.batches.back().state.kind, want.kind) || !join_haze(rest.batches.back().state.haze, want.haze)) {
            close();
            rest.batches.push_back({want, rest.order.size(), 0});
            rest.is_open = true;
        } else {
            rest.batches.back().state.whole &= want.whole, rest.batches.back().state.mixed |= want.mixed;
        }
    }

    // ---- shown again, all at once ---------------------------------------------------
    bool quick() const override { return hidden.on && g_true_depth && merge && readies && !no_stages; }

    bool era_holds() const { return era && era_round == kept.round && era_news == news && era_moves == moves && era_merge == merge; }
    // Notes how the part of a polygon went that has just been put, if it goes the same way wherever it is. Of what is seen through only the depths
    // change with the place, see slack_of().
    void note_plan(const GpuStyle &s, int count)
    {
        GpuPlan *const plan = memory.plan;
        const GpuMemo *const memo = memory.place ? memory.place : pieces;
        if (!plan || s.set_mask || s.check_mask || s.flat || !quick() || !in_view() || !has_kept(memo, count) || way_now.kind == SUB_TEXTURED ||
            way_now.stage < 0 || !stages[way_now.stage].depth || !holds(stages[way_now.stage].area, squeezed(way_now.clip)))
            return;
        if (!era_holds()) {
            if (!++era)
                era = 1;
            era_round = kept.round, era_news = news, era_moves = moves, era_merge = merge;
            all_ways.clear();
        }
        const State &w = way_now;
        const WayKey key(s, w.kind, unsigned(w.look) | unsigned(w.mixed) << 4, w.haze, asked_now, w.clip, w.width, w.still);
        size_t n = all_ways.size();
        while (n > 0 && !(all_ways[n - 1].key == key && all_ways[n - 1].want.like(w) && all_ways[n - 1].want.solid == w.solid))
            n--;
        if (!n) {
            if (all_ways.size() >= 1000)
                return;
            all_ways.push_back({way_now, s, asked_now, key});
            n = all_ways.size();
        }
        going = int(n) - 1;
        note_way(plan, memo, going, count);
    }
    void note_way(GpuPlan *plan, const GpuMemo *memo, int way, int count) const
    {
        if (plan->era != era)
            plan->count[0] = plan->count[1] = 0;        // a first triangle of before
        plan->era = era;
        plan->parts = pieces ? 2 : 1;
        plan->first[piece] = memo->first[piece], plan->state[piece] = uint16_t(way), plan->count[piece] = uint8_t(count);
    }

    // The way that begin() would find for a polygon with exact points of which some is to be seen, if there has been one like it and nothing is to
    // be drawn before it; else -1. The same is asked as in note_plan(), only that these are what begin() is given and not what it has made of it.
    int way_for(const GpuStyle &s, const Box &clip, Look look, uint32_t haze, bool solid, bool mixed)
    {
        if (memory.check || s.set_mask || s.check_mask || s.flat || !quick() || !era_holds() || kept.show != memory.show || corners_full())
            return -1;
        const WayKey key(s, kind_in_part(s, merge), unsigned(look) | unsigned(mixed) << 4, haze, solid, clip, width, still);
        if (going >= 0 && all_ways[size_t(going)].key == key)
            return going;
        for (size_t n = all_ways.size(); n-- > 0;)
            if (all_ways[n].key == key && goes_on(all_ways[n]))
                return int(n);
        return -1;
    }
    // In place of begin(), after depths_of()
    void go(const GpuStyle &s, int way, bool solid)
    {
        gpu_gles_times.went_on++;
        if (way == going) {
            if (s.semi)
                slack_of(s);
            return;
        }
        before.holds = false;
        take_front();
        if (!rest.order.size() && !solids.order.size())
            start_corners();
        State want = all_ways[size_t(way)].want;
        open(want, s, want.look, solid, true, false);
        pending = Box{0, 0, 0, 0};
        going = way;
    }

    // Whether open() can go on there with nothing to be drawn or found out before
    bool goes_on(const Way &w)
    {
        const State &s = w.want;
        const Box to = squeezed(s.clip);
        for (int i = 0; i <= s.stage; i++)
            if ((stages[i].live && holds(stages[i].area, to)) != (i == s.stage))
                return false;
        return s.width == width && s.still == still && stages[s.stage].depth && !no_room(s.stage) && (rest.order.size() || solids.order.size() || stay_corners());
    }

    int again(const GpuHow *how, const GpuCorners *at, const GpuPlan *plans, int from, int to) override
    {
        if (!quick() || !era_holds() || kept.show != memory.show)
            return from;
        going = -1, before.holds = false;
        const bool narrow = !smooth_fbo && width == 1;
        const float large = float(scale);
        int open_way = -1, i = from;
        for (; i < to; i++) {
            if (how[i] == HOW_HIDDEN) {
                memory.hidden++;
                continue;
            }
            const GpuPlan &p = plans[i];
            if (how[i] != HOW_SHOWN || p.era != era || !p.whole())
                break;
            bool can = true;
            for (int k = 0; k < p.parts; k++)
                can = can && (p.state[k] == open_way || goes_on(all_ways[p.state[k]]));
            if (!can)
                break;
            memory.quick++;
            for (int k = 0; k < p.parts; k++) {
                const float *const x = at[i].x + k, *const y = at[i].y + k, *const z = at[i].z + k;
                const int count = p.count[k];
                if (narrow) {
                    float x0 = x[0], y0 = y[0], x1 = x0, y1 = y0;
                    for (int c = 1; c < count; c++)
                        x0 = std::min(x0, x[c]), x1 = std::max(x1, x[c]), y0 = std::min(y0, y[c]), y1 = std::max(y1, y[c]);
                    if (between_pixels(x0 * large, y0 * large, x1 * large, y1 * large))
                        continue;
                }
                const Way &w = all_ways[p.state[k]];
                if (w.style.semi)
                    depths_of(x, y, z, count);
                if (p.state[k] != open_way) {
                    open_way = p.state[k];
                    take_front();
                    if (!rest.order.size() && !solids.order.size())
                        start_corners();
                    State want = w.want;
                    open(want, w.style, want.look, w.asked, true, false);
                    pending = Box{0, 0, 0, 0};
                } else if (w.style.semi) {
                    slack_of(w.style);
                }
                gpu_gles_times.again += unsigned(count);
                Place *const places = kept_ones(p.first[k], count);
                for (int c = 0; c < count; c++)
                    places[c] = {{x[c] * large, y[c] * large, z[c] / 65536.0f, depth_of(z[c])}};
                for (int c = 1; w.style.glow && c < count; c++)
                    places[c].at[3] = depth_out(z[c]);
            }
        }
        return i;
    }

    float width = 1, still = 0;
    void squeeze(float w, float s) override { width = w, still = s, going = -1, before.holds = false; }

    void end(const GpuStyle &s)
    {
        if (!pending.empty())
            mark_dirty(pending);
        if (s.check_mask)
            submit();            // the next one has to see what this one wrote
    }
    Box pending = {};

    // Converts what a textured primitive looks at: the texels u0..u1 x v0..v1 (inclusive) and the CLUT.
    void clean_texture(const GpuStyle &s, int u0, int v0, int u1, int v1)
    {
        if ((u0 | v0 | u1 | v1) & ~255)
            return clean_texels(s, u0, v0, u1, v1);
        clean_texture(s, u0, v0, u1, v1, Piece(look_key(s), u0, v0, u1, v1));
    }
    void clean_texture(const GpuStyle &s, int u0, int v0, int u1, int v1, const Piece &k)
    {
        if ((u0 | v0 | u1 | v1) & ~255)
            return clean_texels(s, u0, v0, u1, v1);
        Cleaned &c = cleaned[size_t(k.number >> 48) & (CLEANED - 1)];
        if (c.key == k.key && c.part == k.part && c.news == news && c.soiled == soiled)
            return;
        clean_texels(s, u0, v0, u1, v1);
        c = {k.key, k.part, news, soiled};
    }
    void clean_texels(const GpuStyle &s, int u0, int v0, int u1, int v1)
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
        o.c1[3] = uint8_t(s.depth | (s.sharp ? M_SHARP : 0) | (s.holes ? M_HOLES : 0) | (s.glow ? M_GLOW : 0) | (s.whole ? M_WHOLE : 0));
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

    Look look_of(const GpuStyle &s) const { return better.sharp && s.sharp ? SHARPENED : PLAIN; }

    // Corners of the same colours, texels and all else, for the shader to work out what is inside
    void corners(const Vertex &model, int count, const float *x, const float *y)
    {
        GpuMemo *const memo = memory.place ? memory.place : pieces;
        const bool are_new = keeps_new(memo, count);
        Vertex made[4];
        std::fill_n(are_new ? new_ones(count) : made, count, model);
        Place *to = are_new ? keep_new(memo, count) : put(made, count);
        for (int i = 0; i < count; i++)
            to[i] = {{x[i], y[i], 1, depth_now}};
    }

    void upright(const Vertex &model, float x0, float y0, float x1, float y1)
    {
        const float x[4] = {x0, x1, x0, x1}, y[4] = {y0, y0, y1, y1};
        corners(model, 4, x, y);
    }

    // texels: GpuTexels(v), if the caller has them
    void exact_polygon(const GpuStyle &s, const GpuVertex *v, int count, const GpuTexels *texels = nullptr)
    {
        float x0 = v[0].exact.x, y0 = v[0].exact.y, x1 = x0, y1 = y0;
        for (int i = 1; i < count; i++) {
            const Exact &e = v[i].exact;
            x0 = std::min(x0, e.x), x1 = std::max(x1, e.x), y0 = std::min(y0, e.y), y1 = std::max(y1, e.y);
        }
        const Box box = {int(floorf(x0)), int(floorf(y0)), int(ceilf(x1)) + 1, int(ceilf(y1)) + 1};
        const float large = float(scale);
        const Box clip = clip_of(s);
        memory.asked++;
        if (memory.expect)
            compare_places(v, count, piece);
        const bool seen = box.meets(clip) && (smooth_fbo || width != 1 || !between_pixels(x0 * large, y0 * large, x1 * large, y1 * large));
        if (!seen) {
            // It may come into the picture while that is shown again: then its corners are there already.
            constexpr int ASIDE = 20, ABOVE = 8;
            if (!memory.first || !memory.place || !kept.show || kept.show != memory.show || corners_full() || s.check_mask || !box.meets({clip.x0 - ASIDE, clip.y0 - ABOVE, clip.x1 + ASIDE, clip.y1 + ABOVE}))
                return;
        }
        Vertex m;
        bool solid, semi = s.semi;
        Look look = READY;
        bool plain = !s.textured;           // nothing about its texture has to be found out again
        const bool held = remembers(), known = held && !memory.check;
        if (known) {
            memcpy(&m, memory.place->model, sizeof m);
            solid = hidden.on && memory.place->solid, semi = memory.place->semi;
            plain = true;
            memory.known++;
        } else {
            const GpuTexels shown = texels ? *texels : GpuTexels(v, s.flat);
            const Sought piece_of = sought(s, shown);
            if (const Found *before = find(piece_of)) {
                memcpy(&m, before->model, sizeof m);
                solid = hidden.on && before->solid, semi = before->semi;
                plain = true;
                if (memory.place)
                    remember_now(&m, sizeof m, semi, solid);
            } else {
                const Ready *ready = s.textured && readies && !s.check_mask ? make_ready(s, shown) : nullptr;
                plain = plain || (ready && !ready->partly);
                if (s.textured && !ready) {
                    if (!seen)
                        return;
                    clean_texture(s, shown.u0, shown.v0, shown.u1, shown.v1);
                }
                semi = s.semi && (ready ? ready->all15 || ready->some15 : !s.textured || !without15(s, shown));     // only texels with bit 15 are semi-transparent
                solid = hidden.on && g_true_depth && s.textured && !semi && !s.set_mask && !s.check_mask && !s.sharp && solid_programs[ready ? READY : PLAIN].id && all_drawn(s, shown);
                m = common_vertex(s);
                if (ready) {
                    m.p01[2] = int16_t(ready->x - ready->u0), m.p01[3] = int16_t(ready->y - ready->v0);
                    m.p2clut[2] = int16_t(ready->u1 - ready->u0 + 1), m.p2clut[3] = ready->all15 ? 1 : ready->some15 ? 2 : 0;
                } else {
                    look = s.textured || s.check_mask ? look_of(s) : ANY;
                }
                m.c0[3] |= F_EXACT;
                m.uv01[2] = uint8_t(shown.u0), m.uv01[3] = uint8_t(shown.v0);
                m.uv2page[0] = uint8_t(shown.u1), m.uv2page[1] = uint8_t(shown.v1);
                if (ready && !ready->partly)
                    found_out(piece_of, &m, sizeof m, semi, solid);
                if (ready && !ready->partly && memory.place && !memory.check) {
                    remember_now(&m, sizeof m, semi, solid);
                } else if (ready && !ready->partly && memory.place) {
                    GpuMemo now;
                    now.there = true, now.semi = semi, now.solid = solid, now.news = news, now.moves = moves;
                    static_assert(sizeof m <= sizeof now.model, "");
                    memset(now.model, 0, sizeof now.model);
                    memcpy(now.model, &m, sizeof m);
                    remember(now);
                } else if (memory.check && remembers()) {
                    mistaken("its texture is not ready");
                }
            }
        }
        Vertex made[4];
        const auto make = [&](Vertex *into) {
            for (int i = 0; i < count; i++) {
                m.c0[0] = v[i].r, m.c0[1] = v[i].g, m.c0[2] = v[i].b;
                m.uv01[0] = v[i].u, m.uv01[1] = v[i].v;
                m.haze[0] = v[i].haze;
                m.p01[0] = v[i].exact.u, m.p01[1] = v[i].exact.v;
                into[i] = m;
            }
        };
        if (!seen) {
            make(made);
            keep(made, count);
            return;
        }
        GpuStyle style = s;
        style.semi = semi;
        depths_of(v, count);
        const uint32_t haze = better.haze ? haze_of(s, v, count) : 0;
        const bool mixed = semi && m.p2clut[3] == 2;
        const int way = plain ? way_for(style, clip, look, haze, solid, mixed) : -1;
        gpu_gles_times.alone++;
        if (way >= 0)
            go(style, way, solid);
        else if (!begin(style, box, look, haze, solid, true, mixed))
            return;
        GpuMemo *const memo = memory.place ? memory.place : pieces;
        Place *to;
        if (known && has_kept(memory.place, count)) {       // all of them but the places are what they were
            gpu_gles_times.again += unsigned(count);
            to = kept_ones(memory.place->first[piece], count);
        } else if (keeps_new(memo, count)) {
            make(new_ones(count));
            to = keep_new(memo, count);
        } else {
            make(made);
            if (held && memory.check && has_kept(memory.place, count) && memcmp(kept.corners.at + memory.place->first[piece], made, size_t(count) * sizeof(Vertex)))
                mistaken("its corners");
            to = put(made, count);
        }
        // The same for every triangle that has this vertex: else GL may round its place differently in two of them and leave a hole.
        for (int i = 0; i < count; i++)
            to[i] = {{v[i].exact.x * large, v[i].exact.y * large, v[i].exact.z / 65536.0f, depth_of(v[i].exact.z)}};
        for (int i = 1; s.glow && i < count; i++)
            to[i].at[3] = depth_out(v[i].exact.z);
        memory.drew++;
        if (way >= 0) {                                     // there is nothing for end() to do, see goes_on()
            if (memory.plan && has_kept(memo, count))
                note_way(memory.plan, memo, way, count);
            return;
        }
        if (plain)
            note_plan(style, count);
        end(s);
    }

    void quad(const GpuStyle &s, const GpuVertex v[4]) override
    {
        if (v[0].exact.z > 0 && !memory.check && remembers())       // only one that was drawn in one piece is remembered
            return exact_polygon(s, v, 4);
        if (v[0].exact.z > 0 && !s.check_mask) {
            const GpuTexels shown(v, s.flat), other(v + 1, s.flat);
            if (shown.u0 == other.u0 && shown.v0 == other.v0 && shown.u1 == other.u1 && shown.v1 == other.v1)
                return exact_polygon(s, v, 4, &shown);
        }
        if (memory.check && remembers())
            mistaken("it is in two pieces");
        pieces = memory.place, memory.place = nullptr;
        const size_t before = kept.corners.size();
        triangle(s, v);
        piece = 1, half = smooth_fbo && !kept.show && kept.corners.size() == before + 3 ? before + 3 : 0;
        triangle(s, v + 1);
        pieces = nullptr, piece = 0, half = 0;
    }

    void triangle(const GpuStyle &s, const GpuVertex in[3]) override
    {
        if (in[0].exact.z > 0)
            return exact_polygon(s, in, 3);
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
        const GpuTexels shown(v);
        const Piece piece_of(s, shown);
        if (s.textured)
            clean_texture(s, shown.u0, shown.v0, shown.u1, shown.v1, piece_of);
        float x[3], y[3];
        GpuStyle style = s;
        style.semi = s.semi && !(s.textured && without15(s, shown, piece_of));      // as in exact_polygon()
        const bool solid = hidden.on && !g_true_depth && s.textured && !style.semi && !s.set_mask && !s.check_mask && !(better.sharp && s.sharp) &&
                           (smooth_fbo || (!memory.place && !pieces && core(v, x, y))) && all_drawn(s, shown, piece_of);      // what is remembered has only one lot of corners
        const uint32_t haze = better.haze ? haze_of(s, v) : 0;
        if (!begin(style, box, look_of(s), haze, solid && smooth_fbo))
            return;

        Vertex m = common_vertex(style);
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
        cover(m, v, in[2]);
        if (solid && !smooth_fbo && begin(style, box, look_of(s), haze, true) && pile == &solids)     // without depths it would only be painted twice
            corners(m, 3, x, y);
        end(s);
    }

    // What of a triangle is a pixel of the picture away from its edges, or more: there the shader has no need to ask what is outside, and it hides what is
    // behind it before any shader runs. The rest of the triangle was drawn just before. false: it is too narrow for that to pay.
    bool core(const GpuVertex v[3], float x[3], float y[3]) const
    {
        const float large = float(scale);
        float side[3], round = 0;       // the one across from each corner
        for (int i = 0; i < 3; i++) {
            const float dx = float(v[(i + 1) % 3].x - v[(i + 2) % 3].x) * large, dy = float(v[(i + 1) % 3].y - v[(i + 2) % 3].y) * large;
            round += side[i] = __builtin_sqrtf(dx * dx + dy * dy);
        }
        const float twice = float((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[1].y - v[0].y) * (v[2].x - v[0].x)) * large * large;
        const float radius = twice / round;     // of the circle within
        if (radius < 4)
            return false;
        float middle_x = 0, middle_y = 0;
        for (int i = 0; i < 3; i++)
            middle_x += float(v[i].x) * large * side[i] / round, middle_y += float(v[i].y) * large * side[i] / round;
        for (int i = 0; i < 3; i++) {
            x[i] = middle_x + (float(v[i].x) * large - middle_x) * (1 - 1 / radius) + 0.5f;
            y[i] = middle_y + (float(v[i].y) * large - middle_y) * (1 - 1 / radius) + 0.5f;
        }
        return true;
    }

    bool halved() const { return half && half == kept.corners.size(); }

    // Geometry that holds every sample of the triangle well inside: its edges moved out by a pixel of the picture, or, where a sharp corner
    // would run far away, the box around it. The vertices of the triangle are at the centres of their samples. With smooth edges it is the triangle
    // itself, its edges between the pixels, and the second one of a quad takes two corners from the first: all but the places is flat, and GLES 3 has what
    // is flat from a triangle's last corner. That is `last`.
    void cover(const Vertex &m, const GpuVertex v[3], const GpuVertex &last)
    {
        if (halved() && kept.places.at[half - 1].at[3] == depth_now) {
            *kept.corners.more(1) = m;
            *kept.places.more(1) = {{float(last.x * scale), float(last.y * scale), 1, depth_now}};
            kept.high = half + 1;
            gpu_gles_times.made++;
            return pile->numbers(uint32_t(kept.from + half - 2), 3);
        }
        float x[3], y[3], nx[3], ny[3];
        if (smooth_fbo) {
            for (int i = 0; i < 3; i++)
                x[i] = float(v[i].x * scale), y[i] = float(v[i].y * scale);
            return corners(m, 3, x, y);
        }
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
                upright(m, std::min({x[0], x[1], x[2]}) - 1.0f, std::min({y[0], y[1], y[2]}) - 1.0f, std::max({x[0], x[1], x[2]}) + 1.0f,
                     std::max({y[0], y[1], y[2]}) + 1.0f);
                return;
            }
            ox[i] = x[i] + (nx[i] + nx[before]) / d;
            oy[i] = y[i] + (ny[i] + ny[before]) / d;
        }
        corners(m, 3, ox, oy);
    }

    // One rectangle, its pixels [x, x+w) x [y, y+h) being the cover too.
    void cell(Vertex m, int x, int y, int w, int h)
    {
        m.c0[3] |= F_RECT;
        m.p01[0] = int16_t(x), m.p01[1] = int16_t(y), m.p01[2] = int16_t(x + w), m.p01[3] = int16_t(y + h);
        upright(m, float(x * scale), float(y * scale), float((x + w) * scale), float((y + h) * scale));
    }

    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override
    {
        if (w <= 0 || h <= 0)
            return;
        Box box = {c.x, c.y, c.x + w, c.y + h};
        if (!box.meets(clip_of(s)))
            return;
        if (!s.textured && !s.semi && !s.check_mask && width == 1 && holds(clip_of(s), box)) {     // so the game begins a picture of a race
            const auto part = [&](uint8_t of255) { return better.full_colour ? std::min(float(of255) / 8, 31.0f) : float(of255 >> 3); };
            if (begin_picture(box, part(c.r), part(c.g), part(c.b), s.set_mask))
                return;
        }
        if (s.textured) {
            bool wraps_u = c.u + w > 256, wraps_v = c.v + h > 256;
            clean_texture(s, wraps_u ? 0 : c.u, wraps_v ? 0 : c.v, wraps_u ? 255 : c.u + w - 1, wraps_v ? 255 : c.v + h - 1);
        }
        if (!begin(s, box, look_of(s)))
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
        if (!begin(style, box, PLAIN))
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
        if (begin_picture({x, y, x + w, y + h}, float(colour & 31), float(colour >> 5 & 31), float(colour >> 10 & 31), colour >> 15))
            return;
        // Within a picture that is being drawn, as for the mirror: it waits with all the rest. So the picture stays the target.
        if (const Box all = {x, y, x + w, y + h}; holds({0, 0, VRAM_W, VRAM_H}, all) && stage_of(all) >= 0) {
            GpuStyle s = {};
            s.clip_x0 = int16_t(x), s.clip_y0 = int16_t(y), s.clip_x1 = int16_t(x + w - 1), s.clip_y1 = int16_t(y + h - 1);
            s.set_mask = colour >> 15;
            const float wide = width, about = still;
            width = 1, still = 0;
            if (begin(s, all, ANY)) {
                Vertex m = common_vertex(s);
                m.c0[0] = uint8_t((colour & 31) << 3), m.c0[1] = uint8_t((colour >> 5 & 31) << 3), m.c0[2] = uint8_t((colour >> 10 & 31) << 3);
                cell(m, x, y, w, h);
                end(s);
            }
            width = wide, still = about;
            return;
        }
        submit();
        common();
        const float r = float((colour & 31) * 8) / 255.0f, g = float((colour >> 5 & 31) * 8) / 255.0f;
        const float b = float((colour >> 10 & 31) * 8) / 255.0f, a = float(colour >> 15);
        // Only the picture side: the texture side follows when somebody looks there, which for the place of the picture is never.
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            const Box all = {px, py, px + pw, py + ph};
            const int on = stage_of(all);
            into_picture(all);
            common();
            const Box from = on >= 0 ? stages[on].area : Box{0, 0, VRAM_W, VRAM_H};
            if (on >= 0)
                to_stage(stages[on]);
            else
                to_picture(), glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
            glEnable(GL_SCISSOR_TEST);
            glScissor((px - from.x0) * scale, (py - from.y0) * scale, pw * scale, ph * scale);
            glClearColor(r, g, b, a);
            gles_clears(GL_COLOR_BUFFER_BIT);
            if (on >= 0)
                return leave_stage(stages[on]);
            mark_dirty(all);
            for (int line = py; line < py + ph; line++) {
                std::fill_n(&vram[size_t(line) * VRAM_W + px], pw, colour);
                drawn.line[line] &= ~whole(px, px + pw);
            }
            written(all);
        });
        glDisable(GL_SCISSOR_TEST);
    }

    void upload(int x, int y, int w, int h, const uint16_t *pixels) override
    {
        if (w <= 0 || h <= 0)
            return;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            const Box b = {px, py, px + pw, py + ph};
            land_at(b);
            const uint64_t m = touched(b.x0, b.x1), full = whole(b.x0, b.x1);
            bool mixed = false;         // a cell of which only a part is new, and the rest is only in the picture
            for (int line = b.y0; line < b.y1; line++)
                mixed = mixed || (drawn.line[line] & m & ~full);
            if (mixed)
                submit();
            for (int row = 0; row < ph; row++) {
                const int line = py + row;
                memcpy(&vram[size_t(line) * VRAM_W + px], pixels + size_t(oy + row) * w + ox, size_t(pw) * 2);
                drawn.line[line] &= ~full;
                const uint64_t later = m & ~drawn.line[line];
                missing.line[line] |= later, raw_old.line[line] |= later;
                dirty.line[line] &= ~later;         // vram has all of these cells
            }
            written(b);
            if (!mixed)
                return;
            // Those cells at once, only the part that is new.
            bind(0, raw);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, VRAM_W);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, px, py, pw, ph, GL_RED_INTEGER, GL_UNSIGNED_SHORT, &vram[size_t(py) * VRAM_W + px]);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            to_picture_side({b});
        });
    }

    // Through the snapshot texture: source and target are the same texture and may overlap. Only the picture side is copied, the texture
    // side follows when asked. The hardware goes row by row from the top, so a target a little below its source repeats rows.
    void copy(int from_x, int from_y, int x, int y, int w, int h) override
    {
        if (w <= 0 || h <= 0)
            return;
        for (const int *from : {&from_x, &x})
            wrapped(*from, from == &x ? y : from_y, w, h, [&](int px, int py, int pw, int ph, int, int) {
                land_at({px, py, px + pw, py + ph});
                into_picture({px, py, px + pw, py + ph});
            });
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
            draws_in({px, py, px + pw, py + ph});
        });
    }

    void read(int x, int y, int w, int h, uint16_t *pixels) override
    {
        if (w <= 0 || h <= 0)
            return;
        bool here = true;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) { here = here && !drawn.any({px, py, px + pw, py + ph}); });
        if (here) {                 // nothing was drawn there: the chip need not be asked
            wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
                for (int row = 0; row < ph; row++)
                    memcpy(pixels + size_t(oy + row) * w + ox, &vram[size_t(py + row) * VRAM_W + px], size_t(pw) * 2);
            });
            return;
        }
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
        const Box from = {d.x, d.y, d.x + d.w, d.y + d.h};
        const bool of_picture = d.enabled && d.w > 0 && d.h > 0 && !d.rgb24, inside = holds({0, 0, VRAM_W, VRAM_H}, from);
        const int on = of_picture && inside ? stage_of(from) : -1;
        if (of_picture && !inside)
            wrapped(d.x, d.y, d.w, d.h, [&](int px, int py, int pw, int ph, int, int) {
                land_at({px, py, px + pw, py + ph});
                into_picture({px, py, px + pw, py + ph});
            });
        else if (of_picture && on < 0)
            into_picture(from);
        submit();
        if (of_picture && inside)
            see_screen(from);
        if (on >= 0)
            settle(stages[on]);
        shown_one();
        if (window_w <= 0 || window_h <= 0)
            return;
        bool shown = d.enabled && d.w > 0 && d.h > 0;
        const bool curves = shown && better.soft_textures && (d.rgb24 || (d.photo && inside)) && enlarged.fits(d.w, d.h, window_h);
        if (curves && d.rgb24) {
            if (drawn.any(Box{d.x, d.y, d.x + (d.w * 3 + 1) / 2, d.y + d.h}.cut({0, 0, VRAM_W, VRAM_H})))
                take_back();            // the black it began with
        } else if (shown && d.rgb24)
            clean(d.x, d.y, (d.w * 3 + 1) / 2, d.h);
        common();
        const auto corners = [&] {
            glBindVertexArray(quad_vao);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        };
        if (curves) {
            if (d.rgb24) {
                bind(0, enlarged.small);
                movie_picture(d);
            } else {
                const Box all = on >= 0 ? stages[on].area : Box{0, 0, VRAM_W, VRAM_H};
                const float across = float(all.x1 - all.x0), down = float(all.y1 - all.y0);
                const float part[4] = {float(d.x - all.x0) / across, float(d.y - all.y0) / down, float(d.w) / across, float(d.h) / down};
                enlarged.take(on >= 0 ? stages[on].texture : picture, part, corners);
            }
            enlarged.enlarge(d.rgb24 ? 248.0f / 255 : 1, corners);     // the shader for the window takes 31 * 8 for white
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (gpu_gles_before_draws)
            gpu_gles_before_draws();
        Lap time;
        const double worked = gpu_gles_thread_ms();
        glViewport(0, 0, window_w, window_h);
        glClearColor(0, 0, 0, 1);
        gles_clears(GL_COLOR_BUFFER_BIT);
        if (shown) {
            int w = 0, h = 0;
            place(d, w, h);
            glViewport((window_w - w) / 2, (window_h - h) / 2, w, h);
            const bool movie = d.rgb24 && !curves;
            const Box all = curves ? Box{d.x, d.y, d.x + d.w, d.y + d.h} : on >= 0 ? stages[on].area : Box{0, 0, VRAM_W, VRAM_H};
            const bool is_all = presents[2].id && all.x0 == d.x && all.y0 == d.y && all.x1 == d.x + d.w && all.y1 == d.y + d.h;
            const Present &p = presents[movie ? 1 : is_all ? 2 : 0];
            const int fine = movie ? 1 : curves ? enlarged.times : scale;
            glUseProgram(p.id);
            const float sharp[2] = {std::max(float(w) / float(d.w * fine), 1.0f), std::max(float(h) / float(d.h * fine), 1.0f)};
            glUniform4f(p.sharp, sharp[0], sharp[1], 0.5f - 0.5f * sharp[0], 0.5f - 0.5f * sharp[1]);
            if (better.television) {
                float share[2];
                television.use(2, w, h, share, true);
                glUniform2fv(p.share, 1, share);
                glUniform1f(p.shift, Television::SHIFT * float(h) / float(w));
            }
            if (movie) {
                bind(1, raw);
                glUniform4i(p.source, d.x, d.y, d.w, d.h);
            } else {
                bind(0, curves ? enlarged.large : on >= 0 ? stages[on].texture : picture);
                const float x = float((d.x - all.x0) * fine), y = float((d.y - all.y0) * fine);
                const float across = float((all.x1 - all.x0) * fine), down = float((all.y1 - all.y0) * fine);
                glUniform4f(p.source, x, y, float(d.w * fine), float(d.h * fine));
                if (better.television) {
                    glUniform2f(p.size, across, down);
                } else {
                    glUniform2f(p.last, float(d.w * fine - 1), float(d.h * fine - 1));
                    glUniform4f(p.place, 1 / across, 1 / down, (x + 0.5f) / across, (y + 0.5f) / down);
                }
            }
            glBindVertexArray(quad_vao);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        plate.draw(window_w, window_h, corners);
        // once a picture is often enough: asking costs time
        gl_ok("in a picture");
        const double last = time.lap();
        gpu_gles_times.last += last, gpu_gles_times.waited = last - (gpu_gles_thread_ms() - worked);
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

void gpu_gles_fps(int fps)
{
    if (g_gl)
        g_gl->plate.fps = fps;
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

void gpu_gles_skip_hidden(bool on) { g_skip_hidden = on; }
void gpu_gles_true_depth(bool on) { g_true_depth = on; }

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
