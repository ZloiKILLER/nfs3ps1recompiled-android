// The GPU backend on OpenGL ES 2.0, for chips that have no more and for drivers that draw badly with 3.0.
//
// GLES 2 has no textures of whole numbers and need not have more than 10 bits of precision in a fragment shader (Mali-400 and 450, common in
// TV boxes, have no more). So what gpu_gles.cpp works out in the shader is done here by the processor and by the fixed parts of the chip:
//  - VRAM is in the program's memory, 16 bits a pixel. What a primitive looks at goes to textures when it is first asked for: the indices of
//    4-bit and 8-bit textures, a byte each, into one large texture, 15-bit ones into another, and the CLUTs in use into a third.
//  - Texture coordinates come to the texture unit straight from the vertices, with no arithmetic between: that way even those chips have
//    enough bits for them. So a texture window is not for the shader: a polygon that runs over its edge is cut into pieces.
//  - GL decides which pixels a triangle has. A pixel right on an edge is not left to the chip: all is moved by the smallest part of a pixel
//    that it knows, and more to the left than up, which is the PS1's rule for them. It comes out as the PS1 has it but for single pixels of
//    long sloping edges.
// The picture, what was drawn, is a texture 1024*scale x 512*scale as in gpu_gles.cpp, a 5-bit part c stored as c*8 and bit 15 in alpha.
//
// Which side is the newer is known for each cell of VRAM, 16 pixels of a line: "drawn" is newer in the picture, "missing" newer in memory.
//
// The pictures of a race and the smooth textures are apart from all this, see gles_fast.h.
//
// Not done: the test of bit 15 before a pixel is drawn (GP0 E6h bit 1). The game never asks for it.
#include <GLES2/gl2.h>

#include <cstddef>
#include <cstring>
#include <string>

#include "gles_fast.h"

namespace {

constexpr int INDEX_SIZE = 2048;        // lines 0-511 and 512-1023: the 4-bit view of VRAM, its left and right halves; 1024-1535: the 8-bit one

struct Spot {
    float pos[4];               // in pixels of the picture, w, and Depth::at()
};
// All else, apart from it: a picture that is shown again, moved, has the same once more, and the chip still has them. See Kept.
struct Vertex {
    float uv[2];                // in the texture, 0 to 1; FINE and PLAIN: in texels, from `origin`; of a glow: the place in it, 1 at its rim
    uint8_t colour[4];          // the last one: how to look at the texture, How
    uint8_t style[4];           // 0 or 255: textured, semi-transparent; 255 for mode 0, 128 for mode 3; the haze
    uint8_t clut[4];            // of a glow: 255 in the second. READY: 255 if its texels have bit 15, 128 if some do; 255 if it has soft holes. Else where it begins in the texture of the CLUTs; FINE: after so many texels less one the texture begins again
    uint8_t bounds[4];          // READY: how far to the right those with bit 15 are, in steps of 16; -; the last u v from `origin`. FINE: the least u v, the greatest; nothing beside them is looked at
    uint16_t origin[2];         // READY: its first texel's place in the texture. FINE: where uv 0 0 is in the texture, in texels
};
static_assert(sizeof(Vertex) == 28 && sizeof(Spot) == 16, "the attributes are set up for this layout");

enum Source : uint8_t { FLAT, INDEXED, DIRECT, READY };
enum How : uint8_t { MIXED = 16, SHARP = 32, SMOOTH = 64, HOLES = 128 };

struct State {
    Kind kind = OPAQUE;
    Source source = FLAT;
    bool dither = false, set_mask = false;
    Box clip = {0, 0, VRAM_W, VRAM_H};
    float width = 1, still = 0;         // squeeze()
    uint32_t haze = 0;                  // haze_of()
    int stage = -1;                     // the target: one of FastGles::stages, or the picture of all VRAM
    bool solid = false;                 // it is of FastGles::Depth's solid ones
    bool whole = false;                 // as solid as those, but it waits with the others: the shader for solid ones does for it
    bool hard = false;                  // something of it is smooth, sharp or has soft holes: it takes the FINE shader
    bool mixed = false;                 // READY: of something only some texels are seen through; else the LEAN shader does
    bool window = false;                // something of it runs over the edge of a texture window, and the shader is to begin the texture again there
    int way() const { return hard ? 1 : window ? 2 : 0; }
};

struct Batch {
    State state;
    size_t first, count;        // of the numbers in its Pile
};

// ---- shaders -------------------------------------------------------------------

const char *const DRAW_ATTRIBUTES[] = {"a_pos", "a_uv", "a_colour", "a_style", "a_clut", "a_bounds", "a_origin", nullptr};
constexpr int DRAW_COUNT = 7;           // of them

// FULL is there for full colour, HAZE for that, and FINE for smooth textures, sharp instruments, textures with holes. Then the shader reckons
// with texels itself, which takes 32 bits: it asks for the four around a point, never for one that is not the polygon's own, and does the
// texture window. That is much work for each pixel, so a draw without any of it has a program of its own: the plain one or, with smooth edges,
// PLAIN, which is FINE for a single texel, but never one beside the polygon's own.
// WINDOW is there if something runs over the edge of a texture window, and always for FINE without PLAIN.
const char *const DRAW_VS = R"(
attribute vec4 a_pos;
attribute vec2 a_uv;
attribute vec4 a_colour;
attribute vec4 a_style;
attribute vec4 a_clut;
uniform vec2 u_size;
uniform vec2 u_squeeze;
uniform float u_dither_step;
varying vec2 v_uv;
varying vec2 v_clut;
varying vec3 v_colour;      // with full colour 1 is 255
varying vec4 v_style;
varying vec3 v_dither;
#ifdef FULL
varying vec2 v_mode;        // what is left of a pixel that is seen through, and of what is behind it
#endif
#ifdef FINE
attribute vec4 a_bounds;
attribute vec2 a_origin;
uniform vec2 u_texel;
varying vec4 v_bounds;      // a quarter of a texel inside the least and the greatest one, so that what a chip makes of it is still that texel
#ifdef WINDOW
varying vec2 v_again;       // the size after which the texture begins again; with the bits for it one through that
#ifdef PRECISE
varying vec2 v_each;        // and that size as a part of the texture
#endif
#endif
varying vec2 v_from;        // where uv 0 0 is in the texture, 0 to 1
varying float v_soft;
#endif
#ifdef READY
attribute vec4 a_bounds;
attribute vec2 a_origin;
uniform vec2 u_texels;
varying vec2 v_second;      // the same place among the texels that have bit 15
#endif
#ifdef EDGES
varying vec4 v_box;
#endif
#ifdef LEAN
varying vec4 v_lean;        // whether it is seen through; whether its holes are soft; the factor of what is there; that of its own colour
#endif
invariant gl_Position;
BACK_HERE
void main()
{
#ifdef READY
    v_second = vec2(a_uv.x + a_bounds.x * 16.0 / u_texels.x, a_uv.y);
#endif
#ifdef EDGES
    v_box = vec4(a_origin + 0.5, a_origin + a_bounds.zw + 0.5) / u_texels.xyxy;
#endif
#ifdef FINE
    v_bounds = a_bounds + vec4(0.25, 0.25, 0.75, 0.75);
#if defined(WINDOW) && defined(PRECISE)
    v_again = 1.0 / (a_clut.zw + 1.0);
    v_each = (a_clut.zw + 1.0) * u_texel;
#elif defined(WINDOW)
    v_again = a_clut.zw + 1.0;
#endif
    v_from = a_origin * u_texel;
    v_soft = a_colour.a;
#endif
    v_uv = a_uv;
    v_clut = (a_clut.xy + 0.5) / 256.0;
#ifdef FULL
    v_colour = a_colour.rgb / 255.0;
    float half_each = step(0.75, a_style.z);    // blend mode 0: B/2 + F/2
    float quarter = step(0.25, a_style.z) - half_each;      // 3: B + F/4
    v_mode = vec2(1.0 - 0.5 * half_each - 0.75 * quarter, 1.0 - 0.5 * half_each);
#else
    v_colour = a_colour.rgb;
#endif
    v_style = a_style;
#ifdef LEAN
    float through = a_style.y * max(a_style.x * step(192.0, a_clut.x), 1.0 - a_style.x);
    v_lean = vec4(through, step(128.0, a_clut.y), v_mode.y * through, mix(1.0, v_mode.x, through));
#endif
    v_dither = vec3(a_pos.xy * u_dither_step * a_pos.z, a_pos.z);      // it goes with the screen, not with the depth
    vec2 at = vec2(a_pos.x * u_squeeze.x + u_squeeze.y, a_pos.y);
    gl_Position = vec4((at / u_size * 2.0 - 1.0) * a_pos.z, deep() * a_pos.z, a_pos.z);
}
)";

// Fragment shaders get their precision and perhaps PRECISE, INDEXED, DIRECT or READY, and DITHER before them. EDGES is READY with smooth edges or
// with several looks for a pixel: there a place in the texture may lie beside the polygon's own.
// SOLID is for a polygon that has a texture, no hole and nothing seen through it: what is left then of the arithmetic, with the same result. And no
// `discard`, with which many chips run the shader before they look at the depth.
// LEAN is READY with full colour for what is drawn in one go and blended, and of which either every texel is seen through or none: it does not look for
// bit 15 beside the texture, and what is the same all over a polygon comes from its corners.
// DEPTH is READY for what only gives its depth and is not seen through: whether the pixel is wholly drawn is all it finds out, and the compiler drops the rest.
const char *const DRAW_FS = R"(
uniform mediump sampler2D u_texture;
#if defined(FULL) && defined(PLAIN)
uniform highp sampler2D u_cluts;
#else
uniform mediump sampler2D u_cluts;
#endif
uniform mediump sampler2D u_dither;
uniform vec4 u_pass;        // whether to draw what is not semi-transparent, what is; the least alpha; whether alpha is bit 15, 2: only the depth
                            // is wanted, of what is drawn wholly
uniform float u_unit;       // a step of 31, in the picture
#ifdef HAZE
uniform vec3 u_haze;
#endif
varying STRAIGHT vec2 v_uv;
varying vec2 v_clut;
varying vec3 v_colour;
varying vec4 v_style;
varying STRAIGHT vec3 v_dither;
#ifdef FULL
varying vec2 v_mode;
#define TOP (248.0 / 255.0)     // 31 in the picture
#endif
#ifdef READY
uniform STRAIGHT vec2 u_texels;
varying STRAIGHT vec2 v_second;
#endif
#ifdef EDGES
varying STRAIGHT vec4 v_box;
#endif
#ifdef LEAN
varying vec4 v_lean;
#endif
#ifdef FINE
varying vec4 v_bounds;
#ifdef WINDOW
#ifdef PRECISE
varying vec2 v_again;
varying vec2 v_each;
#else
varying mediump vec2 v_again;
#endif
#endif
varying vec2 v_from;
varying mediump float v_soft;
uniform vec2 u_texel;       // the size of one, of the texture's
uniform float u_scale;

vec4 look_at(vec2 i)        // whole numbers
{
#if !defined(WINDOW)
    vec2 uv = clamp(i + 0.5, v_bounds.xy, v_bounds.zw) * u_texel + v_from;
#elif defined(PRECISE)
    vec2 uv = fract(clamp(i + 0.5, v_bounds.xy, v_bounds.zw) * v_again) * v_each + v_from;
#else
    vec2 again = floor(v_again + 0.5);      // whole, whatever a chip makes of it on the way from the corners
    vec2 uv = fract(clamp(i + 0.5, v_bounds.xy, v_bounds.zw) / again) * again * u_texel + v_from;
#endif
#ifdef INDEXED
    float index = texture2D(u_texture, uv).r;
    return texture2D(u_cluts, vec2(index * 0.99609375 + v_clut.x, v_clut.y));
#else
    return texture2D(u_texture, uv);
#endif
}

// The chip may give no more than 10 bits. These are the 31 steps, whole, as the PS1's arithmetic wants them.
vec4 even(vec4 texel)
{
    return vec4(floor(texel.rgb * 31.875 + 0.5) / 31.875, texel.a);
}

vec4 texel_at(vec2 i)
{
    return even(look_at(i));
}

// Of what is drawn at all: the colour by its share, and the share
vec4 part(vec4 texel, float share)
{
    return vec4(texel.rgb, 1.0) * (share * step(0.25, texel.a));
}

#define TEXEL mediump vec4
TEXEL near(vec2 i, float none)
{
    vec2 inside = clamp(i + 0.5, v_bounds.xy, v_bounds.zw);
    TEXEL texel = look_at(i);
    texel.a = none > 0.5 && inside != i + 0.5 ? 0.0 : texel.a;
    return texel;
}
#ifndef PLAIN
SHARP_HERE
// rest: how much of the pixel is drawn, and how much of that has bit 15
vec4 texel_here(out vec2 rest)
{
    rest = vec2(1.0);
    if (v_style.x < 0.5)
        return vec4(1.0);
#ifdef DERIVATIVES
    vec2 step_uv = fwidth(v_uv);
    float steep = max(1.0 / max(max(step_uv.x, step_uv.y), 0.001), 1.0);
#else
    float steep = 2.0;
#endif
    if (v_soft > 16.0 && v_soft < 48.0) {
        vec4 texel = sharp_texel(v_uv, u_scale, rest);
        return vec4(texel.rgb, rest.x > 0.0 ? 1.0 : 0.0);
    }
    vec4 own = texel_at(floor(v_uv));
    rest.y = step(0.75, own.a);
    if (v_soft < 16.0)
        return own;
    float holes = step(112.0, v_soft);
    vec2 i = floor(v_uv - 0.5);
    vec2 f = v_uv - 0.5 - i;
    vec4 a = texel_at(i);
    vec4 b = texel_at(i + vec2(1.0, 0.0));
    vec4 c = texel_at(i + vec2(0.0, 1.0));
    vec4 d = texel_at(i + 1.0);
    vec4 share = vec4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
    vec4 sum = part(a, share.x) + part(b, share.y) + part(c, share.z) + part(d, share.w);
    float sum15 = dot(step(vec4(0.75), vec4(a.a, b.a, c.a, d.a)), share);
    rest.y = step(sum.a, sum15 * 2.0);
    if (holes > 0.5)            // The edge is a pixel wide. What is seen through, as smoke, has none: it goes as the texels do.
        rest.x = clamp((sum.a - 0.5) * mix(steep, 1.0, v_style.y * rest.y) + 0.5, 0.0, 1.0);
    if (holes > 0.5 ? rest.x <= 0.0 : sum.a < 0.5)
        return vec4(0.0);
    if (v_soft > 112.0 && v_soft < 160.0 && own.a > 0.25)       // holes only: elsewhere the texels are as they are
        return own;
    return vec4(sum.rgb / max(sum.a, 0.0001), 1.0);
}
#endif
#endif
#ifdef READY
STRAIGHT vec2 over = vec2(0.0), down = vec2(0.0);       // from this pixel to the next ones, in the texture

// The texture here, and `beside` it. A look mixes four texels. Where a pixel covers more than that, as on the road far away, it takes four looks all
// over the pixel: with one it would show some of them only, and others in the next picture.
vec4 looked(STRAIGHT vec2 beside)
{
#ifdef DERIVATIVES
    STRAIGHT vec2 a = over * u_texels, b = down * u_texels;
    if (max(dot(a, a), dot(b, b)) > 1.44) {
#define LOOK(x, y) texture2D(u_texture, clamp(v_uv + over * (x) + down * (y), v_box.xy, v_box.zw) + beside)
        vec4 sum = LOOK(-0.125, -0.375);        // added to one by one: a sum of nothing but looks has 16 bits
        sum += LOOK(0.375, -0.125);
        sum += LOOK(0.125, 0.375);
        sum += LOOK(-0.375, 0.125);
        return sum * 0.25;
    }
#endif
#ifdef EDGES
    return texture2D(u_texture, clamp(v_uv, v_box.xy, v_box.zw) + beside);
#else
    return texture2D(u_texture, v_uv + beside);
#endif
}
#endif

void main()
{
#if defined(READY) && defined(DERIVATIVES)
    over = dFdx(v_uv), down = dFdy(v_uv);
#endif
#ifdef FULL
    vec3 value = clamp(v_colour, 0.0, 1.0);
#else
    vec3 value = floor(clamp(v_colour, 0.0, 255.0) + 0.5);
#endif
    float semi = v_style.y;
    float bit15 = 0.0;
    float drawn = 1.0;          // of the pixel
#ifdef SOLID
#ifdef READY
    vec4 texel = looked(vec2(0.0));
#elif !defined(INDEXED)
    vec4 texel = texture2D(u_texture, v_uv);
#elif defined(PLAIN)
#ifdef FULL
    vec4 texel = look_at(floor(v_uv));      // all its bits, so it need not be made even
#else
    vec4 texel = texel_at(floor(v_uv));
#endif
#else
    vec4 texel = texture2D(u_cluts, vec2(texture2D(u_texture, v_uv).r * 0.99609375 + v_clut.x, v_clut.y));
#endif
#ifdef FULL
    value = clamp(texel.rgb * value * 1.9921875, 0.0, 1.0);
#elif defined(READY)
    value = floor(texel.rgb * 31.875 * value * 0.0625 + 0.125);      // a look has 16 bits, and may be a trifle below the whole step that it stands for
#else
    value = floor(floor(texel.rgb * 31.875 + 0.5) * value * 0.0625 + 0.03125);
#endif
#ifdef HAZE
#ifdef FULL
    value = mix(value, u_haze, v_style.w);
#else
    value = mix(min(value, 255.0), u_haze, v_style.w);
    value = floor(value + 0.5);
#endif
#endif
#else
#ifdef READY
    vec4 sum = looked(vec2(0.0));
    // The texels that are not drawn are 0 in all four, so this is what FINE adds up: the colour by its share, and the share.
#ifdef DERIVATIVES
    vec2 step_uv = fwidth(v_uv) * u_texels;
    float steep = max(1.0 / max(max(step_uv.x, step_uv.y), 0.001), 1.0);
#else
    float steep = 2.0;
#endif
#ifdef LEAN
    semi = v_lean.x;
    drawn = mix(step(0.5, sum.a), clamp((sum.a - 0.5) * mix(steep, 1.0, semi) + 0.5, 0.0, 1.0), v_lean.y);      // as below
    drawn = mix(1.0, drawn, v_style.x);
#else
#ifndef DEPTH
    bit15 = v_style.x * step(0.75, v_clut.x);
    if (v_clut.x > 0.25 && v_clut.x < 0.75)
        bit15 = step(sum.a, looked(v_second - v_uv).a * 2.0);
#endif
    steep = mix(steep, 1.0, semi * bit15);      // The edge is a pixel wide. What is seen through, as smoke, has none: it goes as the texels do.
    drawn = mix(step(0.5, sum.a), clamp((sum.a - 0.5) * steep + 0.5, 0.0, 1.0), step(0.5, v_clut.y));
    drawn = mix(1.0, drawn, v_style.x);
    if (u_pass.w > 0.5)         // without blending all of it or nothing. After the line above: v_style.x may be a trifle less than 1
        drawn = step(u_pass.w * 0.48 + 0.02, drawn);
#endif
    if (drawn <= 0.0)
        discard;
    vec4 texel = vec4(sum.rgb / max(sum.a, 0.001), 1.0);
#endif
#if defined(INDEXED) || defined(DIRECT)
#if defined(PLAIN) && defined(FULL)
    vec4 texel = look_at(floor(v_uv));
    texel = v_style.x < 0.5 ? vec4(1.0) : texel;
#elif defined(PLAIN)
    vec4 texel = v_style.x < 0.5 ? vec4(1.0) : texel_at(floor(v_uv));
#elif defined(FINE)
    vec2 rest;
    vec4 texel = texel_here(rest);
    if (u_pass.w > 0.5) {       // without blending all of it or nothing
        texel.a *= step(u_pass.w * 0.48 + 0.02, rest.x);
        rest = vec2(1.0, step(0.5, rest.y));
    }
    drawn = rest.x;
#elif defined(INDEXED)
    float index = texture2D(u_texture, v_uv).r;
    vec4 texel = texture2D(u_cluts, vec2(index * 0.99609375 + v_clut.x, v_clut.y));
#else
    vec4 texel = texture2D(u_texture, v_uv);
#endif
    if (texel.a + 1.0 - v_style.x < 0.25)
        discard;
#if defined(FINE) && !defined(PLAIN)
    bit15 = v_style.x * rest.y;
#else
    bit15 = v_style.x * step(0.75, texel.a);
#endif
#endif
#if defined(INDEXED) || defined(DIRECT) || defined(READY)
#ifndef LEAN
    semi *= max(bit15, 1.0 - v_style.x);
#endif
#ifdef FULL
    value *= v_style.x < 0.5 ? vec3(1.0) : texel.rgb * 1.9921875;
#else
    // texel * colour / 16, whole: 3 more bits than VRAM has, so that dithering works on it
#if defined(READY) || (defined(FINE) && !defined(PLAIN))
    vec3 five = texel.rgb * 31.875;         // what is mixed is between two of the 31 steps
#else
    vec3 five = floor(texel.rgb * 31.875 + 0.5);
#endif
#ifdef READY
    value = mix(value, floor(five * value * 0.0625 + 0.125), v_style.x);
#else
    value = mix(value, floor(five * value * 0.0625 + 0.03125), v_style.x);
#endif
#endif
#endif
    if (v_clut.y - v_style.x > 0.4) {       // without a texture this is only so of a glow, see GLOW_RIM
        STRAIGHT float falls = max(1.0 - dot(v_uv, v_uv), 0.0);
        value *= falls * falls;
#ifndef FULL
        value = floor(value + 0.5);
#endif
    }
    // what is added or taken away gets less in the haze, it does not get its colour
#ifdef FULL
#if defined(HAZE) && defined(LEAN)
    value = mix(min(value, 1.0), u_haze * (1.0 + semi - 2.0 * v_lean.z), v_style.w);
#elif defined(HAZE)
    value = mix(min(value, 1.0), u_haze * (1.0 - semi * (2.0 * v_mode.y - 1.0)), v_style.w);
#endif
#else
    float mode0 = step(0.75, v_style.z);
    float mode3 = step(0.25, v_style.z) - mode0;
#ifdef HAZE
    value = mix(min(value, 255.0), u_haze * (1.0 - semi * (1.0 - mode0)), v_style.w);
    value = floor(value + 0.5);
#endif
#endif
#endif                      // SOLID
#ifdef DITHER
    value += floor(texture2DProj(u_dither, v_dither).r * 31.875 + 0.5) - 4.0;
#endif
#ifdef FULL
#ifdef NARROW
    vec3 colour = min(value / TOP, 1.0);
#else
    vec3 colour = min(value, TOP);
#endif
#else
    vec3 colour = clamp(floor(value * 0.125 + 0.0625), 0.0, 31.0);
#endif
#if defined(DEPTH)
    gl_FragColor = vec4(0.0);
#elif defined(SOLID) && defined(FULL)
    gl_FragColor = vec4(colour, 0.0);
#elif defined(SOLID)
    gl_FragColor = vec4(colour * u_unit, 0.0);
#elif defined(LEAN)
    gl_FragColor = vec4(colour * (v_lean.w * drawn), 1.0 - (1.0 - v_lean.z) * drawn);
#else
#if defined(INDEXED) || defined(DIRECT) || defined(READY)       // else both are always drawn, see draw_kind()
    if (mix(u_pass.x, u_pass.y, semi) < 0.5)
        discard;
#endif
    // B/2 + F/2: the factor of what is there, a half, goes out in alpha. B + F/4: F cut to 5 bits first, as the hardware does.
    // With blending on, alpha is that factor: 0 where the pixel replaces what is there.
#ifdef FULL
    float alpha = mix(bit15 * u_pass.w, v_mode.y, semi);
    float factor = mix(1.0, v_mode.x, semi) * drawn;
#else
    colour = mix(colour, floor(colour * 0.25 + 0.0625), semi * mode3);
    float alpha = mix(bit15 * u_pass.w, 1.0 - 0.5 * mode0, semi);
    float factor = u_unit * (1.0 - 0.5 * semi * mode0) * drawn;
#endif
    alpha = 1.0 - (1.0 - alpha) * drawn;
    gl_FragColor = vec4(colour * factor, max(alpha, u_pass.z));
#endif
}
)";

const char *const QUAD_ATTRIBUTES[] = {"a_pos", "a_uv", nullptr};
const char *const QUAD_VS = R"(
attribute vec2 a_pos;       // -1 to 1
attribute vec2 a_uv;
varying vec2 v_uv;
void main()
{
    v_uv = a_uv;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

// From the 15-bit view into the picture (u_view 1), or a part of the picture as it is (0)
const char *const COPY_FS = R"(
uniform mediump sampler2D u_texture;
uniform float u_view;
uniform float u_unit;
varying STRAIGHT vec2 v_uv;
void main()
{
    vec4 c = texture2D(u_texture, v_uv);
    gl_FragColor = mix(c, vec4(c.rgb * 31.875 * u_unit, step(0.75, c.a)), u_view);
}
)";

// To the window. Where the shader has the bits for it: sharp bilinear, texels keep their size and only the window's pixel on a border between
// two is mixed. Elsewhere the chip's own bilinear filter. This runs for every pixel of the window, so what is the same for all of them is reckoned
// before. WHOLE: the picture is all of the texture, and the chip itself takes nothing from beside that.
const char *const PRESENT_VS = R"(
attribute vec2 a_pos;       // -1 to 1
attribute vec2 a_uv;        // 0 to 1 over the picture, or, without the bits, the place in the texture
varying vec2 v_uv;
#ifdef PRECISE
uniform vec4 u_source;      // x, y, w, h in the texture's pixels
#endif
void main()
{
#ifdef PRECISE
    v_uv = a_uv * u_source.zw - 0.5;        // in the texture's pixels, from the middle of the picture's first one
#else
    v_uv = a_uv;
#endif
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";
const char *const PRESENT_FS = R"(
uniform mediump sampler2D u_texture;
uniform float u_gain;       // 31 is to be white
varying STRAIGHT vec2 v_uv;
#ifdef PRECISE
uniform vec2 u_last;        // the last pixel of the picture
uniform vec4 u_sharp;       // pixels of the window for one of the texture's, and what goes to it
uniform vec4 u_place;       // of a pixel in the texture: its size, and where the first one's middle is
#endif
void main()
{
#ifdef PRECISE
#ifdef WHOLE
    vec2 p = v_uv;
#else
    vec2 p = clamp(v_uv, vec2(0.0), u_last);
#endif
    vec2 i = floor(p);
    vec2 f = clamp((p - i) * u_sharp.xy + u_sharp.zw, 0.0, 1.0);
    vec3 c = texture2D(u_texture, (i + f) * u_place.xy + u_place.zw).rgb;
#else
    vec3 c = texture2D(u_texture, v_uv).rgb;
#endif
    gl_FragColor = vec4(c * u_gain, 1.0);       // more than white is white
}
)";

// The same as an old television. Every place in a texture comes from the vertices, for the chips without the bits.
// TILED: one look for both waves, see Television::use(). The three colours are on one line, so what is reckoned for that is reckoned once.
const char *const TELEVISION_VS = R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
uniform vec2 u_share;       // of the waves' texture: the width and the height of the picture
uniform float u_shift;      // of red and blue, in v_uv
varying vec2 v_uv;
varying vec2 v_red;
varying vec2 v_blue;
#ifdef TILED
varying vec2 v_waves;
#else
varying vec2 v_line;
varying vec2 v_column;
#endif
void main()
{
    v_uv = a_uv;
    v_red = a_uv + vec2(u_shift, 0.0);
    v_blue = a_uv - vec2(u_shift, 0.0);
#ifdef TILED
    v_waves = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5) * u_share;
#else
    v_line = vec2((0.5 - a_pos.y * 0.5) * u_share.y, 0.5);
    v_column = vec2((a_pos.x * 0.5 + 0.5) * u_share.x, 0.5);
#endif
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";
const char *const TELEVISION_FS = R"(
uniform mediump sampler2D u_texture;
uniform mediump sampler2D u_waves;
uniform float u_gain;
uniform vec4 u_source;
uniform vec2 u_size;
uniform vec2 u_sharp;
varying STRAIGHT vec2 v_uv;
varying STRAIGHT vec2 v_red;
varying STRAIGHT vec2 v_blue;
#ifdef TILED
varying STRAIGHT vec2 v_waves;
#else
varying STRAIGHT vec2 v_line;
varying STRAIGHT vec2 v_column;
#endif
void main()
{
#ifdef PRECISE
    // as PRESENT_FS, x of red, green and blue, and their y
    vec4 size = vec4(u_source.zzz, u_source.w);
    vec4 p = clamp(vec4(v_red.x, v_uv.x, v_blue.x, v_uv.y) * size, vec4(0.5), size - 0.5) - 0.5;
    vec4 i = floor(p);
    vec4 f = clamp((p - i - 0.5) * vec4(u_sharp.xxx, u_sharp.y) + 0.5, 0.0, 1.0);
    vec4 at = (vec4(u_source.xxx, u_source.y) + i + 0.5 + f) / vec4(u_size.xxx, u_size.y);
    vec3 c = vec3(texture2D(u_texture, at.xw).r, texture2D(u_texture, at.yw).g, texture2D(u_texture, at.zw).b);
#else
    vec3 c = vec3(texture2D(u_texture, v_red).r, texture2D(u_texture, v_uv).g, texture2D(u_texture, v_blue).b);
#endif
    c = min(c * u_gain, vec3(1.0));
#ifdef TILED
    vec4 waves = texture2D(u_waves, v_waves);
    float wave = waves.r + waves.g - 1.0;
#else
    float wave = texture2D(u_waves, v_line).r + texture2D(u_waves, v_column).g - 1.0;
#endif
    gl_FragColor = vec4(c + c * (1.0 - c) * wave * 2.0, 1.0);
}
)";

// ---- the backend -----------------------------------------------------------------

struct Gl2Backend : FastGles {
    Cells missing;
    Cells old[3];                       // by GpuStyle::depth: the view of it, a texture, is older than vram

    bool precise = false, narrow = false;       // the shaders have 32 bits; the picture has 5 5 5 1 bits
    bool full = false, soft = false, sharp = false, holes = false, fine = false;        // what of `better` is possible; FINE shaders
    GLuint picture = 0, picture_fbo = 0, small = 0, small_fbo = 0, held = 0, indices = 0, direct = 0, cluts = 0, dither = 0, movie = 0;
    GLuint buffers[4] = {}, orders[4] = {}, loose_buffers[4] = {}, kept_buffers[3] = {};
    bool tiled = false;                 // Television::can_tile(), and the shader has the bits for it
    unsigned buffer_at = 0;

    // A program keeps its uniforms from picture to picture: what they have already is not sent again.
    struct Uniform {
        GLint at = -1;
        float has[4] = {};
        bool is_new(const float (&now)[4])
        {
            const bool other = at >= 0 && memcmp(has, now, sizeof has);
            memcpy(has, now, sizeof has);
            return other;
        }
        void set(float a, float b) { if (is_new({a, b, 0, 0})) glUniform2f(at, a, b); }
        void set(float a, float b, float c) { if (is_new({a, b, c, 0})) glUniform3f(at, a, b, c); }
        void set(float a, float b, float c, float d) { if (is_new({a, b, c, d})) glUniform4f(at, a, b, c, d); }
    };
    struct Program {
        GLuint id = 0;
        GLint back = -1;
        Uniform squeeze, pass, haze, texels;
    } programs[4][2][3], solid_programs[4][2][2];       // by Source, with dithering (full colour has none), and State::way(); READY is always hard
    Program depth_program;              // for what is READY and only gives its depth
    GLuint copy_program = 0;
    GLint copy_view = -1;
    struct Present {
        GLuint id = 0;
        GLint gain = -1, source = -1, size = -1, sharp = -1, share = -1, shift = -1, last = -1, place = -1;
    } presents[2];                      // 1: the picture is all of its texture

    using Waiting = Pile<Batch>;        // only the numbers: the corners are in `kept` and `loose`
    Waiting rest, solids;               // all in the game's order, and before them the solid ones, see Depth
    Waiting fronts, gathered;           // numbers of vertices of `rest`: those of its primitives that hide others, see Layer
    bool front_open = false, front_flat = false;        // the last primitive is one, from there on; it has no texture
    size_t front_from = 0;
    Waiting *pile = &rest;              // for the primitive that is being made
    bool texels = false;                // the open one has its uv in texels: Vertex::uv

    // The corners. Those of a picture that will be shown again stay on the chip: they are sent when it is shown first, and never written to after
    // that. When it is shown again only their places are new, and what it had not then, the loose ones: what comes in from the side, and what is cut
    // off near the camera. The triangles stay in the game's order: a draw is only parted where it goes from one kind to the other. The solid ones
    // and the others are apart: some chips take all vertices between the first and the last that a draw has. So there are four lots, each with
    // numbers from 0 on, as GLES 2 promises 16 bits for them and no more. Most chips can do 32: they are used if a lot is that large. A picture that
    // is not shown again has all among the kept ones. If the bits are enough for both, the others go on after the solid ones when all is sent
    // (in_one): then where the corners are has to be said anew only between the kept and the loose ones.
    static constexpr uint32_t IS_LOOSE = 1u << 24;      // in the numbers that wait
    static constexpr size_t MOST_LOOSE = 12000, MOST_RUNS = 24;     // more draws than that are not worth it: all are sent again
    size_t most_numbers = 65535;
    struct Lot {
        Row<Vertex> corners;
        Row<Spot> places;
        size_t sent = 0;                // so many are on the chip
        size_t low = ~size_t(0), high = 0;      // which places this submit() wants
    };
    struct Kept {
        Lot lots[2];                    // the solid ones, and the others
        uint32_t show = 0, round = 0;   // GpuMemory::show, and the number of this set
        bool filling = true;            // what is new goes here and not to the loose ones
        size_t runs = 0, others = 0;    // of the last submit(): how often it changed between the two, and how many were loose
    } kept;
    Lot loose[2];
    unsigned kept_at = 0;
    std::vector<uint32_t> marked;       // the numbers with IS_LOOSE, if there are loose ones
    std::vector<uint32_t> large_order;  // in place of `order` if there are more corners than 16 bits can say
    bool many = false, in_one = false;
    std::vector<size_t> runs;           // where in them it goes from one kind to the other
    GpuMemo *halves = nullptr;          // of a quad that is drawn as two triangles, and which one it is
    int half = 0;
    bool noted = false;                 // the memo has the first triangle of this primitive, and there is no room for another
    Vertex corners_made[3];             // corner() fills a triangle
    Spot places_made[3];
    int made_now = 0;

    // For again(): how a primitive went into the piles, for all that do so alike. GpuPlan::state is one's number.
    struct Way {
        State want;
        GpuStyle style;
        bool asked;                     // it was asked for as a solid one: only its outline counts for the depths
        WayKey key;                     // of what begin() was given
    };
    std::vector<Way> all_ways;
    State way_now;                      // of the last begin()
    bool asked_now = false;
    uint32_t era = 0, era_round = 0, era_news = 0, era_moves = 0;       // what is said by a GpuPlan of this era holds as long as the others are the same
    bool era_merge = false;
    int going = -1;                     // the way that is open, if the last primitive was one of those and nothing has come between
    // The same for those without true depth: what the last one asked for. One that asks for the same goes where that went, wherever in its clip it is.
    struct Before {
        State want;
        bool holds = false, solid = false, sky = false, merge = false;      // solid: it was asked for as one; `want` has how it went
    } before;

    std::vector<Box> boxes;             // of the primitives in an open SUB_TEXTURED batch: they must not overlap
    float width = 1, still = 0;
    float beside_x = 1.0f / 16, beside_y = 1.0f / 16;       // how far a triangle with whole coordinates is moved, left and up

    // ---- for gles_fast.h --------------------------------------------------------
    void plain() override { common(); }
    GLuint stage_texture(int w, int h) override { return target(w, h, GL_LINEAR); }
    void into_picture(const Box &b) override { want_picture(b); }
    void whole_drawn(const Box &b) override
    {
        for (int y = b.y0; y < b.y1; y++)
            missing.line[y] &= ~touched(b.x0, b.x1);
    }
    bool fetch(const Box &b, bool is_texels) override
    {
        if (is_texels)
            want_texels(b);
        else
            want_memory(b);
        return true;
    }
    void from_stage(const Stage &s) override
    {
        const Box &b = s.area;
        move_area(s.texture, b.x1 - b.x0, b.y1 - b.y0, {0, 0, b.x1 - b.x0, b.y1 - b.y0}, picture_fbo, VRAM_W, VRAM_H, b);
    }
    void to_stage_from_picture(const Stage &s) override
    {
        const Box &b = s.area;
        move_area(picture, VRAM_W, VRAM_H, b, s.fbo, b.x1 - b.x0, b.y1 - b.y0, {0, 0, b.x1 - b.x0, b.y1 - b.y0});
    }
    // Pixel for pixel; all sizes in those of the PS1
    void move_area(GLuint from, int from_w, int from_h, const Box &a, GLuint to, int to_w, int to_h, const Box &b)
    {
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, to);
        glViewport(0, 0, to_w * scale, to_h * scale);
        glUseProgram(copy_program);
        glUniform1f(copy_view, 0);
        bind(0, from);
        filter(GL_NEAREST);
        quad(float(b.x0 * scale), float(b.y0 * scale), float(b.x1 * scale), float(b.y1 * scale), to_w * scale, to_h * scale, float(a.x0 * scale),
             float(a.y0 * scale), float(a.x1 * scale), float(a.y1 * scale), float(from_w * scale), float(from_h * scale));
        draw_quads();
        filter(GL_LINEAR);
    }

    // ---- making and unmaking ----------------------------------------------------
    static GLuint texture(GLenum format, GLenum type, int w, int h, GLint filter, GLint wrap, const void *pixels = nullptr)
    {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GLint(format), w, h, 0, format, type, pixels);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
        return t;
    }

    float unit() const { return narrow ? 1.0f / 31 : 8.0f / 255; }
    GLuint target(int w, int h, GLint filter) const { return texture(GL_RGBA, narrow ? GL_UNSIGNED_SHORT_5_5_5_1 : GL_UNSIGNED_BYTE, w, h, filter, GL_CLAMP_TO_EDGE); }

    bool create() override
    {
        for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; i++) {}     // not ours
        GLint largest = 0, viewport[2] = {};
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largest);
        glGetIntegerv(GL_MAX_VIEWPORT_DIMS, viewport);
        if (largest < INDEX_SIZE) {
            port_log("gpu_gles2: textures of %d are too small", largest);
            return false;
        }
        largest = std::min(largest, viewport[0]);
        while (scale > 1 && VRAM_W * scale > largest)
            scale--;
        GLint parts = 4;                // bits of a pixel's place; 4 are promised, today's chips have 8
        glGetIntegerv(GL_SUBPIXEL_BITS, &parts);
        beside_x = parts >= 8 ? 2.0f / 256 : 1.0f / 16;
        beside_y = parts >= 8 ? 1.0f / 256 : 1.0f / 16;
        GLint range[2] = {}, bits = 0;
        glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &bits);
        precise = bits > 0 && !g_few_bits;
        gles_clears.find();

        glActiveTexture(GL_TEXTURE0);
        // 8 bits a channel are not promised by GLES 2, only 5: but nearly every chip has them
        for (int i = 0; i < 2 && !picture_fbo; i++) {
            narrow = i;
            glDeleteTextures(1, &picture);
            picture = target(VRAM_W * scale, VRAM_H * scale, GL_LINEAR);
            if (glGetError() == GL_OUT_OF_MEMORY)
                return false;
            picture_fbo = gles_framebuffer(picture);
        }
        if (scale > 1) {
            small = target(VRAM_W, VRAM_H, GL_NEAREST);
            small_fbo = gles_framebuffer(small);
        }
        indices = texture(GL_LUMINANCE, GL_UNSIGNED_BYTE, INDEX_SIZE, INDEX_SIZE, GL_NEAREST, GL_REPEAT);
        direct = texture(GL_RGBA, GL_UNSIGNED_BYTE, VRAM_W, VRAM_H, GL_NEAREST, GL_REPEAT);
        cluts = texture(GL_RGBA, GL_UNSIGNED_BYTE, 256, 256, GL_NEAREST, GL_REPEAT);
        const int steps[16] = {-4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2};
        uint8_t table[16];
        for (int i = 0; i < 16; i++)
            table[i] = uint8_t((steps[i] + 4) * 8);
        dither = texture(GL_LUMINANCE, GL_UNSIGNED_BYTE, 4, 4, GL_NEAREST, GL_REPEAT, table);
        if (!picture_fbo || (scale > 1 && !small_fbo) || !gl_ok("making the textures") || scale > g_highest_scale)
            return false;
        glGenBuffers(4, buffers);
        glGenBuffers(4, orders);
        glGenBuffers(4, loose_buffers);
        glGenBuffers(3, kept_buffers);

        full = better.full_colour && !narrow;
        soft = better.soft_textures && precise;
        common();
        several = better.soft_edges && precise ? Multisample::find() : Multisample();
        if (several.attach && several.works())
            smooth_fbo = several.framebuffer(picture);
        if (!gl_ok("making the picture for smooth edges")) {
            glDeleteFramebuffers(1, &smooth_fbo);
            smooth_fbo = 0;
        }
        sharp = better.sharp && precise, holes = better.soft_holes && precise;
        fine = soft || sharp || holes || smooth_fbo;
        if (smooth_fbo)                 // The edges of what has whole coordinates go between the pixels: else a flat picture had a pale line around it.
            beside_x = beside_y = 0.5f;
        find_hidden();
        step = unit();
        if (soft && g_true_depth)       // it is only for textures of the world with exact points
            make_readies(READY_SMALL);
        const char *able = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS)), *with = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        const bool large = (able && strstr(able, "GL_OES_element_index_uint")) || (with && strstr(with, "OpenGL ES 3"));
        most_numbers = large ? 200000 : 65535;
        gpu_gles_is = {full, soft, smooth_fbo != 0};
        auto told = [](bool wanted, bool possible, const char *what) { return !wanted ? std::string() : std::string(possible ? ", " : ", not possible: ") + what; };
        port_log("gpu_gles2: up to %u corners in one go", unsigned(most_numbers));
        port_log("gpu_gles2: scale %d%s%s%s%s", scale, told(better.full_colour, full, "full colour").c_str(), told(better.soft_textures, soft, "smooth textures").c_str(),
                 told(better.soft_edges, smooth_fbo, "smooth edges").c_str(), better.television ? ", as an old television" : "");

        const std::string better_head = std::string(full ? "#define FULL\n" : "") + (better.haze ? "#define HAZE\n" : "");
        const char *extensions = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        const std::string derivatives = extensions && strstr(extensions, "GL_OES_standard_derivatives") ? "#extension GL_OES_standard_derivatives : enable\n#define DERIVATIVES\n" : "";
        std::string draw_fs = DRAW_FS;
        draw_fs.replace(draw_fs.find("SHARP_HERE"), strlen("SHARP_HERE"), SHARP_GLSL);
        const std::string head = std::string(precise ? "precision highp float;\n#define PRECISE\n" : "precision mediump float;\n") +
                                 (bits > 0 ? "#define STRAIGHT highp\n" : "#define STRAIGHT\n");       // from the vertices straight to a texture
        // With full colour the plain shader needs no more than 16 bits, and many chips do twice as much with those. The PS1's own rounding does.
        const std::string few = std::string("precision mediump float;\n") + (bits > 0 ? "#define STRAIGHT highp\n" : "#define STRAIGHT\n");
        const auto draw_program = [&](Program &p, int source, bool dithered, bool hard, bool window, bool solid, bool depth = false, bool lean = false) {
            const std::string kind = source == INDEXED ? "#define INDEXED\n" : source == DIRECT ? "#define DIRECT\n" : source == READY ? smooth_fbo || !derivatives.empty() ? "#define READY\n#define EDGES\n" : "#define READY\n" : "";
            const std::string look = better_head + (solid ? "#define SOLID\n" : depth ? "#define DEPTH\n" : lean ? "#define LEAN\n" : "") + (source == READY ? "" : hard ? "#define FINE\n#define WINDOW\n" : smooth_fbo ? "#define FINE\n#define PLAIN\n" : "") +
                                     (window ? "#define WINDOW\n" : "") + (narrow ? "#define NARROW\n" : "");
            p.id = gles_program((look + (precise ? "#define PRECISE\n" : "") + (source == READY ? kind : "") + with_back(DRAW_VS)).c_str(),
                                ((source == READY || (holes && hard && !solid) ? derivatives : "") + (!full || (source != READY && (hard || smooth_fbo)) ? head : few) + look + kind +
                                                          (dithered ? "#define DITHER\n" : "") + draw_fs).c_str(), solid ? "solid" : depth ? "depth" : "draw", DRAW_ATTRIBUTES);
            if (!p.id)
                return false;
            glUseProgram(p.id);
            p.squeeze.at = glGetUniformLocation(p.id, "u_squeeze");
            p.pass.at = glGetUniformLocation(p.id, "u_pass"), p.back = glGetUniformLocation(p.id, "u_back");
            p.haze.at = glGetUniformLocation(p.id, "u_haze");
            glUniform1f(glGetUniformLocation(p.id, "u_scale"), float(scale));
            glUniform2f(glGetUniformLocation(p.id, "u_size"), float(VRAM_W * scale), float(VRAM_H * scale));
            glUniform1f(glGetUniformLocation(p.id, "u_dither_step"), 1.0f / float(4 * scale));
            glUniform1f(glGetUniformLocation(p.id, "u_unit"), unit());
            if (source == DIRECT)
                glUniform2f(glGetUniformLocation(p.id, "u_texel"), 1.0f / VRAM_W, 1.0f / VRAM_H);
            else if (source == READY)
                p.texels.at = glGetUniformLocation(p.id, "u_texels");     // it may grow
            else
                glUniform2f(glGetUniformLocation(p.id, "u_texel"), 1.0f / INDEX_SIZE, 1.0f / INDEX_SIZE);
            glUniform1i(glGetUniformLocation(p.id, "u_texture"), 0);
            glUniform1i(glGetUniformLocation(p.id, "u_cluts"), 1);
            glUniform1i(glGetUniformLocation(p.id, "u_dither"), 2);
            return true;
        };
        for (int n = 0; n < 24; n++) {
            const int source = n / 6, dithered = n / 3 % 2, way = n % 3;
            if ((full && dithered) || (source == READY ? way != 1 || !readies : source == FLAT ? way != 0 : way == 1 ? !fine : way == 2 && !smooth_fbo))
                continue;                   // submit() does not ask for it
            if (!draw_program(programs[source][dithered][way], source, dithered, way == 1, way == 2, false))
                return false;
        }
        if (full && readies && !draw_program(programs[READY][0][2], READY, false, true, false, false, false, true))
            programs[READY][0][2].id = 0;       // the other one does for all
        for (int n = 0; n < 6 && hidden.on; n++) {
            const int source = n / 2 == 1 ? READY : INDEXED, dithered = n % 2, window = n / 4;
            if ((source == INDEXED || readies) && !(full && dithered) && !(window && !smooth_fbo))
                if (!draw_program(solid_programs[source][dithered][window], source, dithered, source == READY, window, true))
                    hidden.on = false;      // all is painted then
        }
        if (hidden.on && readies && g_true_depth && !draw_program(depth_program, READY, false, true, false, false, true))
            hidden.on = false;
        else if (hidden.on && readies && g_true_depth)
            glUniform1f(depth_program.back, hidden.front());
        copy_program = gles_program(QUAD_VS, (head + COPY_FS).c_str(), "copy", QUAD_ATTRIBUTES);
        tiled = precise && Television::can_tile();
        const std::string tiles = tiled ? "#define TILED\n" : "";
        for (Present &p : presents) {
            const std::string look = std::string(precise ? "#define PRECISE\n" : "") + (&p == &presents[1] ? "#define WHOLE\n" : "");
            if (&p == &presents[1] && (better.television || !precise))
                break;                      // the first one does
            p.id = better.television ? gles_program((tiles + TELEVISION_VS).c_str(), (head + tiles + TELEVISION_FS).c_str(), "present", QUAD_ATTRIBUTES)
                                     : gles_program((look + PRESENT_VS).c_str(), (head + look + PRESENT_FS).c_str(), "present", QUAD_ATTRIBUTES);
            if (!p.id)
                return false;
            const auto uniform = [&](const char *name) { return glGetUniformLocation(p.id, name); };
            glUseProgram(p.id);
            p.gain = uniform("u_gain"), p.source = uniform("u_source"), p.size = uniform("u_size"), p.sharp = uniform("u_sharp"), p.share = uniform("u_share");
            p.shift = uniform("u_shift"), p.last = uniform("u_last"), p.place = uniform("u_place");
            glUniform1i(uniform("u_texture"), 0);
            glUniform1i(uniform("u_waves"), 1);
        }
        if (!copy_program)
            return false;
        glUseProgram(copy_program);
        copy_view = glGetUniformLocation(copy_program, "u_view");
        glUniform1f(glGetUniformLocation(copy_program, "u_unit"), unit());
        glUniform1i(glGetUniformLocation(copy_program, "u_texture"), 0);

        // Everything black, on both sides.
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, picture_fbo);
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glClearColor(0, 0, 0, 0);
        gles_clears(GL_COLOR_BUFFER_BIT);
        start_anew();
        missing = Cells();
        for (Cells &c : old)
            memset(c.line, 0xFF, sizeof c.line);
        forget_cluts();
        rest.clear(), solids.clear(), fronts.clear();
        forget_corners();
        front_open = false;
        return gl_ok("making the backend");
    }

    void destroy(bool context_alive) override
    {
        if (context_alive) {
            const GLuint textures[] = {picture, small, held, indices, direct, cluts, dither, movie};
            const GLuint fbos[] = {smooth_fbo, picture_fbo, small_fbo};
            glDeleteFramebuffers(3, fbos);
            glDeleteTextures(8, textures);
            glDeleteBuffers(4, buffers);
            glDeleteBuffers(4, orders);
            glDeleteBuffers(4, loose_buffers);
            glDeleteBuffers(3, kept_buffers);
            glDeleteProgram(depth_program.id);
            for (auto &of_source : solid_programs)
                for (auto &all : of_source)
                    for (Program &p : all)
                        glDeleteProgram(p.id);
            for (auto &of_source : programs)
                for (auto &all : of_source)
                    for (Program &p : all)
                        glDeleteProgram(p.id);
            glDeleteProgram(copy_program);
            for (Present &p : presents)
                glDeleteProgram(p.id);
        }
        television.destroy(context_alive);
        enlarged.destroy(context_alive);
        plate.destroy(context_alive);
        drop_all(context_alive);
        picture = small = held = indices = direct = cluts = dither = movie = smooth_fbo = picture_fbo = small_fbo = 0;
        memset(buffers, 0, sizeof buffers);
        memset(orders, 0, sizeof orders);
        memset(loose_buffers, 0, sizeof loose_buffers);
        memset(kept_buffers, 0, sizeof kept_buffers);
        depth_program = Program();
        for (auto &of_source : solid_programs)
            for (auto &all : of_source)
                for (Program &p : all)
                    p = Program();
        for (auto &of_source : programs)
            for (auto &all : of_source)
                for (Program &p : all)
                    p = Program();
        copy_program = 0;
        presents[0] = presents[1] = Present();
    }

    bool alive() const override { return picture_fbo; }
    ~Gl2Backend() override { destroy(true); }

    // ---- state that every pass wants ----------------------------------------------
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
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }

    static void bind(int unit, GLuint t)
    {
        glActiveTexture(GLenum(GL_TEXTURE0 + unit));
        glBindTexture(GL_TEXTURE_2D, t);
    }

    static void filter(GLint how)       // of the texture bound last
    {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, how);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, how);
    }

    // The next buffer with this in it. New storage each time, and buffers in turn: no driver has to wait for what is being drawn.
    void buffer(const void *data, size_t bytes)
    {
        glBindBuffer(GL_ARRAY_BUFFER, buffers[buffer_at++ % 4]);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(bytes), data, GL_STREAM_DRAW);
    }

    // What draws binds this one: the fewer changes of it in a picture, the better.
    void to_picture() const { glBindFramebuffer(GL_FRAMEBUFFER, smooth_fbo ? smooth_fbo : picture_fbo); }

    static void attributes(int count, int stride, std::initializer_list<std::pair<int, size_t>> floats, std::initializer_list<std::pair<bool, size_t>> bytes)
    {
        GLuint i = 0;
        for (const auto &f : floats)
            glVertexAttribPointer(i++, f.first, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void *>(f.second));
        for (const auto &b : bytes)
            glVertexAttribPointer(i++, 4, GL_UNSIGNED_BYTE, b.first, stride, reinterpret_cast<const void *>(b.second));
        for (GLuint n = 0; n < DRAW_COUNT; n++) {
            if (int(n) < count)
                glEnableVertexAttribArray(n);
            else
                glDisableVertexAttribArray(n);
        }
    }

    // ---- quads between the sides ----------------------------------------------------
    std::vector<float> quads;

    // A rectangle of a target w x h pixels large, from one of a texture; both in their own pixels
    void quad(float x0, float y0, float x1, float y1, int w, int h, float u0, float v0, float u1, float v1, float tw, float th)
    {
        const float x[2] = {x0 / float(w) * 2 - 1, x1 / float(w) * 2 - 1}, y[2] = {y0 / float(h) * 2 - 1, y1 / float(h) * 2 - 1};
        const float u[2] = {u0 / tw, u1 / tw}, v[2] = {v0 / th, v1 / th};
        for (int corner : {0, 1, 2, 2, 1, 3})
            quads.insert(quads.end(), {x[corner & 1], y[corner >> 1], u[corner & 1], v[corner >> 1]});
    }

    void draw_quads()
    {
        buffer(quads.data(), quads.size() * sizeof(float));
        attributes(2, 16, {{2, 0}, {2, 8}}, {});
        glDrawArrays(GL_TRIANGLES, 0, GLsizei(quads.size() / 4));
        quads.clear();
    }

    // Rectangles of vram go into the picture through the 15-bit view.
    void put(const std::vector<Box> &all)
    {
        for (const Box &b : all)
            land_at(b);
        submit();
        for (const Box &b : all) {
            view(2, b);
            quad(float(b.x0 * scale), float(b.y0 * scale), float(b.x1 * scale), float(b.y1 * scale), VRAM_W * scale, VRAM_H * scale, float(b.x0), float(b.y0),
                 float(b.x1), float(b.y1), VRAM_W, VRAM_H);
        }
        common();
        to_picture();
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glUseProgram(copy_program);
        glUniform1f(copy_view, 1);
        bind(0, direct);
        draw_quads();
    }

    // Brings the picture up to date in an area.
    void want_picture(const Box &b)
    {
        if (!missing.any(b))
            return;
        std::vector<Box> all;
        missing.take(b, [&](const Box &part) { all.push_back(part); });
        put(all);
    }

    void take_back() override { want_memory({0, 0, VRAM_W, VRAM_H}); }

    // Brings vram up to date in an area: the only thing that has the processor wait for the chip.
    void want_memory(const Box &b)
    {
        if (!drawn.any(b))
            return;
        gpu_gles_work.turns++;
        land_at(b);
        submit();
        std::vector<Box> all;
        drawn.take(b, [&](const Box &part) { all.push_back(part); });
        if (scale > 1) {                // the pixels that stand for the PS1's own, at scale 1
            common();
            glBindFramebuffer(GL_FRAMEBUFFER, small_fbo);
            glViewport(0, 0, VRAM_W, VRAM_H);
            glUseProgram(copy_program);
            glUniform1f(copy_view, 0);
            bind(0, picture);
            filter(GL_NEAREST);
            const float to_first = 0.5f - float(scale) / 2;         // the middle of the first of scale pixels, not of all
            for (const Box &p : all)
                quad(float(p.x0), float(p.y0), float(p.x1), float(p.y1), VRAM_W, VRAM_H, float(p.x0 * scale) + to_first, float(p.y0 * scale) + to_first,
                     float(p.x1 * scale) + to_first, float(p.y1 * scale) + to_first, float(VRAM_W * scale), float(VRAM_H * scale));
            draw_quads();
            filter(GL_LINEAR);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, scale > 1 ? small_fbo : picture_fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        std::vector<uint8_t> pixels;
        for (const Box &p : all) {
            const int w = p.x1 - p.x0, h = p.y1 - p.y0;
            pixels.resize(size_t(w) * h * 4);
            glReadPixels(p.x0, p.y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            const uint8_t *from = pixels.data();
            for (int y = p.y0; y < p.y1; y++) {
                uint16_t *to = &vram[size_t(y) * VRAM_W + p.x0];
                for (int x = 0; x < w; x++, from += 4)
                    *to++ = uint16_t(from[0] >> 3 | from[1] >> 3 << 5 | from[2] >> 3 << 10 | (from[3] > 63 ? 0x8000 : 0));
            }
            changed(p);
        }
    }

    // vram has something new there.
    void changed(const Box &b)
    {
        const uint64_t m = touched(b.x0, b.x1);
        written(b);
        for (int y = b.y0; y < b.y1; y++)
            for (Cells &c : old)
                c.line[y] |= m;
    }

    // ---- what primitives look at -----------------------------------------------------
    static void rgba(uint16_t word, uint8_t *to)
    {
        to[0] = uint8_t((word & 31) << 3);
        to[1] = uint8_t((word >> 5 & 31) << 3);
        to[2] = uint8_t((word >> 10 & 31) << 3);
        to[3] = !word ? 0 : word & 0x8000 ? 255 : 128;      // not drawn; semi-transparent if the primitive is; never so
    }

    // Brings the view of a depth up to date in an area of VRAM.
    void view(int depth, const Box &b)
    {
        if (!old[depth].any(b))
            return;
        submit();                       // what waits may look at what was there
        bind(0, depth == 2 ? direct : indices);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        old[depth].take(b, [&](const Box &part) {
            // the two halves of the 4-bit view are in different places
            for (Box p : {Box{part.x0, part.y0, depth ? part.x1 : std::min(part.x1, VRAM_W / 2), part.y1}, Box{depth ? VRAM_W : std::max(part.x0, VRAM_W / 2), part.y0, part.x1, part.y1}}) {
                if (p.empty())
                    continue;
                const int each = depth == 1 ? 2 : 4, w = p.x1 - p.x0, h = p.y1 - p.y0;     // bytes for a word
                bytes.resize(size_t(w) * h * each);
                uint8_t *to = bytes.data();
                for (int y = p.y0; y < p.y1; y++) {
                    const uint16_t *from = &vram[size_t(y) * VRAM_W + p.x0];
                    for (int x = 0; x < w; x++, from++, to += each) {
                        if (depth == 2)
                            rgba(*from, to);
                        else if (depth == 1)
                            to[0] = uint8_t(*from), to[1] = uint8_t(*from >> 8);
                        else
                            to[0] = *from & 15, to[1] = *from >> 4 & 15, to[2] = *from >> 8 & 15, to[3] = uint8_t(*from >> 12);
                    }
                }
                if (depth == 2)
                    glTexSubImage2D(GL_TEXTURE_2D, 0, p.x0, p.y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
                else if (depth == 1)
                    glTexSubImage2D(GL_TEXTURE_2D, 0, p.x0 * 2, p.y0 + 1024, w * 2, h, GL_LUMINANCE, GL_UNSIGNED_BYTE, bytes.data());
                else
                    glTexSubImage2D(GL_TEXTURE_2D, 0, p.x0 * 4 % INDEX_SIZE, p.y0 + p.x0 / (VRAM_W / 2) * 512, w * 4, h, GL_LUMINANCE, GL_UNSIGNED_BYTE, bytes.data());
            }
        });
    }

    // The CLUTs in use: a line of the texture has one of 256 colours or 16 of 16. New ones take the lines in turn.
    struct Place {
        uint32_t owner = 0, version = 0;        // x / 16, y, depth and 1 above them; 0: nobody's
    };
    std::vector<Place> places = std::vector<Place>(256 * 16);
    std::vector<uint16_t> place_of = std::vector<uint16_t>(size_t(2) * 64 * VRAM_H);        // the last one of each CLUT
    std::vector<uint16_t> clut_words = std::vector<uint16_t>(256 * 256);
    std::vector<uint8_t> clut_pixels = std::vector<uint8_t>(256 * 256 * 4);
    uint32_t line_used[256] = {}, submitted = 1;        // the count of submit() for which a line is needed
    int next_line = 0, open_line = -1, open_places = 0, new_from = 256, new_to = 0;

    void forget_cluts()
    {
        std::fill(places.begin(), places.end(), Place());
        next_line = 0, open_line = -1, open_places = 0, new_from = 256, new_to = 0;
        memset(line_used, 0, sizeof line_used);
        submitted++;
    }

    int take_line()
    {
        const int line = next_line;
        next_line = (next_line + 1) & 255;
        if (line_used[line] == submitted)
            submit();
        for (int i = 0; i < 16; i++)
            places[size_t(line) * 16 + i] = Place();
        if (line == open_line)
            open_places = 0;
        return line;
    }

    // Where the CLUT begins in the texture, line * 16 + x / 16
    int clut(const GpuStyle &s)
    {
        const int count = s.depth ? 256 : 16, y = s.clut_y & (VRAM_H - 1), x = s.clut_x & (VRAM_W - 1);
        for (int from = x, left = count; left > 0;) {
            const int part = std::min(left, VRAM_W - from);
            want_memory({from, y, from + part, y + 1});
            left -= part, from = 0;
        }
        const uint32_t owner = 1u << 20 | uint32_t(s.depth) << 16 | uint32_t(y) << 6 | uint32_t(x / 16);
        uint16_t &place = place_of[(size_t(s.depth) * VRAM_H + y) * 64 + x / 16];
        const bool mine = places[place].owner == owner;
        if (mine && places[place].version == version[y])
            return place;
        uint16_t words[256];
        for (int i = 0; i < count; i++)
            words[i] = vram[size_t(y) * VRAM_W + ((x + i) & (VRAM_W - 1))];
        if (mine && !memcmp(&clut_words[size_t(place) * 16], words, size_t(count) * 2)) {       // something else of the line is new
            places[place].version = version[y];
            return place;
        }
        if (s.depth) {
            place = uint16_t(take_line() * 16);
        } else {
            if (!open_places)
                open_line = take_line(), open_places = 16;
            place = uint16_t(open_line * 16 + 16 - open_places--);
        }
        places[place] = {owner, version[y]};
        memcpy(&clut_words[size_t(place) * 16], words, size_t(count) * 2);
        for (int i = 0; i < count; i++)
            rgba(words[i], &clut_pixels[(size_t(place) * 16 + i) * 4]);
        new_from = std::min(new_from, place / 16);
        new_to = std::max(new_to, place / 16 + 1);
        return place;
    }

    // ---- batches ---------------------------------------------------------------------
    void close()
    {
        rest.close();
        boxes.clear();
    }

    std::vector<uint16_t> order;

    // Draws all that waits, in one go: one buffer, and the target changes no more than it has to.
    void submit() override
    {
        going = -1, before.holds = false;
        take_front();
        close();
        solids.close(), fronts.close();
        if (rest.batches.empty() && solids.batches.empty())
            return;
        gather(fronts, gathered, depth_way, [](uint32_t number) { return bool(number & IS_LOOSE); });
        if (gpu_gles_before_draws)
            gpu_gles_before_draws();
        Lap time;
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        bind(1, cluts);
        if (new_from < new_to)
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, new_from, 256, new_to - new_from, GL_RGBA, GL_UNSIGNED_BYTE, &clut_pixels[size_t(new_from) * 1024]);
        new_from = 256, new_to = 0;
        bind(2, dither);

        common();
        put_in_order();
        gpu_gles_times.order += time.lap();
        Whence from[4];
        send(from);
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
        GLuint used = 0, texels_of = 0;     // the program and the texture that are bound, and the scissor
        Box cut_to = {0, 0, 0, 0};
        // The target and the clip; false if nothing of the batch can be seen.
        const auto clip_to = [&](const State &s, GLuint program, Uniform &squeeze) {
            target(s);
            const float left = s.still * float(scale) * (1 - s.width);
            const Box all = on >= 0 ? stages[on].area : Box{0, 0, VRAM_W, VRAM_H};
            const Box clip = Box{int(lroundf(float(s.clip.x0 * scale) * s.width + left)), s.clip.y0 * scale, int(lroundf(float(s.clip.x1 * scale) * s.width + left)),
                                 s.clip.y1 * scale}.cut({all.x0 * scale, all.y0 * scale, all.x1 * scale, all.y1 * scale});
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
            const bool lean = s.source == READY && !s.mixed && s.kind == ADD_TEXTURED && !s.set_mask && programs[READY][0][2].id;
            Program &p = depth && s.source == READY ? depth_program : s.solid || s.whole ? solid_programs[s.source][s.dither][s.window] : programs[s.source][s.dither][s.source == FLAT ? 0 : lean ? 2 : s.way()];
            if (!clip_to(s, p.id, p.squeeze))
                return nullptr;
            if (s.source == READY)
                p.texels.set(float(ready_size), float(ready_size));
            const float one = full ? 1.0f / 255 : 1;
            p.haze.set(float(s.haze >> 16 & 255) * one, float(s.haze >> 8 & 255) * one, float(s.haze & 255) * one);
            if (const GLuint wanted = s.source == DIRECT ? direct : s.source == READY ? readies : indices; s.source != FLAT && wanted != texels_of)
                bind(0, texels_of = wanted);
            return &p;
        };
        const size_t solid_ones = solids.order.size();
        int bound = -1;
        const auto draw = [&](size_t first, size_t count) {
            const size_t end = first + count;
            auto next = std::upper_bound(runs.begin(), runs.end(), first);
            while (first < end) {
                const size_t to = next == runs.end() ? end : std::min(*next++, end);
                const int lot = (first < solid_ones || in_one ? 0 : 1) + (!marked.empty() && marked[first] & IS_LOOSE ? 2 : 0);
                if (lot != bound)
                    look_at(from[lot]), bound = lot;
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
                    draw_kind(s.kind, s.set_mask && s.kind != OPAQUE, [&](int pass, bool blended) {
                        p->pass.set(pass != 2, pass != 1, pass == 3 || (s.set_mask && !blended), !blended);
                        draw(first, b.count);
                    });
            },
            [&](const Batch &b, size_t first) {
                if (b.state.source == FLAT) {
                    if (cover(b.state))
                        draw(first, b.count);
                } else if (Program *p = ready_for(b.state, true)) {
                    p->pass.set(1, 1, 0, 2);
                    if (p != &depth_program)            // that one has it always
                        glUniform1f(p->back, hidden.front());
                    draw(first, b.count);
                    if (p != &depth_program)
                        glUniform1f(p->back, 0);
                }
            });
        if (on >= 0)
            leave_stage(stages[on]);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        rest.clear(), solids.clear(), fronts.clear();
        kept.others = loose[0].corners.size() + loose[1].corners.size(), kept.runs = runs.size();
        for (Lot &l : kept.lots)
            l.low = ~size_t(0), l.high = 0;
        for (Lot &l : loose)
            l.corners.clear(), l.places.clear();
        number = 0;
        submitted++;
        gpu_gles_times.draw += time.lap();
    }

    // ---- the corners ---------------------------------------------------------------
    void forget_corners()
    {
        for (Lot &l : kept.lots)
            l.corners.clear(), l.places.clear(), l.sent = 0, l.low = ~size_t(0), l.high = 0;
        for (Lot &l : loose)
            l.corners.clear(), l.places.clear();
        kept.runs = kept.others = 0;
        if (!++kept.round)
            kept.round = 1;
        kept.show = memory.show;
        kept.filling = true;
    }
    // Whether there is no room for so many more, wherever they come to
    bool corners_full(size_t more) const { return std::max(kept.lots[0].corners.size(), kept.lots[1].corners.size()) + more > most_numbers; }
    // Whether those that the chip has can stay, when nothing waits and something will
    bool stay_corners(size_t more) const { return kept.show && kept.show == memory.show && kept.runs <= MOST_RUNS && kept.others < MOST_LOOSE && !corners_full(more); }
    void start_corners(size_t more)
    {
        if (!stay_corners(more))
            forget_corners();
        else
            kept.filling = memory.first;
    }

    // Whether they are drawn now or not. Who comes next in the picture is told where they are.
    GpuMemo *memo() const { return noted ? nullptr : memory.place ? memory.place : halves; }
    static uint8_t noted_as(int count, bool solid) { return uint8_t(count | (solid ? 128 : 0)); }
    template <class Make> size_t keep(int count, bool solid, Make make)       // make(Vertex *): writes them
    {
        Lot &l = kept.lots[!solid];
        const size_t first = l.corners.size();
        make(l.corners.more(size_t(count)));
        l.places.more(size_t(count));
        if (GpuMemo *m = memo())
            m->round[half] = kept.round, m->first[half] = uint32_t(first), m->count[half] = noted_as(count, solid);
        return first;
    }
    Spot *kept_ones(size_t first, int count)
    {
        Lot &l = kept.lots[pile != &solids];
        l.low = std::min(l.low, first), l.high = std::max(l.high, first + size_t(count));
        pile->numbers(uint32_t(first), count);
        return l.places.at + first;
    }
    bool has_kept(const GpuMemo *m, int count) const { return m && m->round[half] == kept.round && m->count[half] == noted_as(count, pile == &solids); }
    bool is_kept(const GpuMemo *m, const Vertex *made, int count) const
    {
        return !memcmp(kept.lots[pile != &solids].corners.at + m->first[half], made, size_t(count) * sizeof(Vertex));
    }
    // Puts the corners of a triangle, or of a quad, into `pile`. Where they are is for the caller to say.
    Spot *lay(const Vertex *made, int count)
    {
        GpuMemo *const m = memo();
        Spot *to;
        if (has_kept(m, count) && is_kept(m, made, count)) {
            gpu_gles_times.again += unsigned(count);
            to = kept_ones(m->first[half], count);
        } else {
            if (m)
                m->round[half] = 0;
            gpu_gles_times.made += unsigned(count);
            Lot &l = loose[pile != &solids];
            if (!kept.show || kept.filling || l.corners.size() >= MOST_LOOSE) {
                to = kept_ones(keep(count, pile == &solids, [&](Vertex *into) { memcpy(into, made, size_t(count) * sizeof(Vertex)); }), count);
            } else {
                pile->numbers(uint32_t(l.corners.size()) | IS_LOOSE, count);
                memcpy(l.corners.more(size_t(count)), made, size_t(count) * sizeof(Vertex));
                to = l.places.more(size_t(count));
            }
        }
        noted = true;
        return to;
    }

    // As lay() of corners that are not kept yet, which the caller then writes where `into` is: before there are more.
    Spot *room_for(int count, Vertex *&into)
    {
        gpu_gles_times.made += unsigned(count);
        Lot &l = loose[pile != &solids];
        Spot *to;
        if (!kept.show || kept.filling || l.corners.size() >= MOST_LOOSE) {
            to = kept_ones(keep(count, pile == &solids, [&](Vertex *at) { into = at; }), count);
        } else {
            if (GpuMemo *const m = memo())
                m->round[half] = 0;
            pile->numbers(uint32_t(l.corners.size()) | IS_LOOSE, count);
            into = l.corners.more(size_t(count));
            to = l.places.more(size_t(count));
        }
        noted = true;
        return to;
    }

    void put_in_order()
    {
        runs.clear(), marked.clear();
        const size_t solid_ones = kept.lots[0].corners.size(), others = kept.lots[1].corners.size();
        many = std::max(solid_ones, others) > 65535;
        in_one = many || solid_ones + others <= 65535;
        if (!loose[0].corners.size() && !loose[1].corners.size()) {
            if (many)
                without_loose(large_order);
            else
                without_loose(order);
            return;
        }
        order_of(solids, turned(solids), rest, fronts, marked);
        uint32_t was = marked[0] & IS_LOOSE;
        for (size_t i = 0; i < marked.size(); i += 3)           // a triangle is of one kind
            if (const uint32_t is = marked[i] & IS_LOOSE; is != was)
                runs.push_back(i), was = is;
        if (many)
            without_marks(large_order);
        else
            without_marks(order);
        gpu_gles_times.runs += unsigned(runs.size());
    }
    template <class To> void without_loose(std::vector<To> &to) const
    {
        order_of(solids, turned(solids), rest, fronts, to);
        To *at = to.data();
        const To before = To(kept.lots[0].corners.size());
        for (size_t i = solids.order.size(), end = in_one ? to.size() : 0; i < end; i++)
            at[i] = To(at[i] + before);
    }
    template <class To> void without_marks(std::vector<To> &to) const
    {
        const size_t others = in_one ? solids.order.size() : marked.size(), before[2] = {kept.lots[0].corners.size(), loose[0].corners.size()};
        to.resize(marked.size());
        for (size_t i = 0; i < others; i++)
            to[i] = To(marked[i] & ~IS_LOOSE);
        for (size_t i = others; i < marked.size(); i++)
            to[i] = To((marked[i] & ~IS_LOOSE) + before[marked[i] / IS_LOOSE]);
    }

    // Where a lot is: its places and all else, in bytes from the beginning of a buffer
    struct Whence {
        GLuint places = 0, corners = 0;
        size_t places_at = 0, corners_at = 0;
    };
    void look_at(const Whence &s) const
    {
        const auto at = [&](size_t offset) { return reinterpret_cast<const void *>(s.corners_at + offset); };
        glBindBuffer(GL_ARRAY_BUFFER, s.places);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Spot), reinterpret_cast<const void *>(s.places_at));
        glBindBuffer(GL_ARRAY_BUFFER, s.corners);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, uv)));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, colour)));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), at(offsetof(Vertex, style)));
        glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, clut)));
        if (!fine)
            return;
        glVertexAttribPointer(5, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, bounds)));
        glVertexAttribPointer(6, 2, GL_UNSIGNED_SHORT, GL_FALSE, sizeof(Vertex), at(offsetof(Vertex, origin)));
    }

    // Two pieces one after the other into the buffer that is bound, with new storage.
    static size_t fill_buffer(const void *a, size_t of_a, const void *b, size_t of_b, GLenum use)
    {
        if (!of_a || !of_b) {
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(of_a + of_b), of_a ? a : b, use);
        } else {
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(of_a + of_b), nullptr, use);
            glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(of_a), a);
            glBufferSubData(GL_ARRAY_BUFFER, GLintptr(of_a), GLsizeiptr(of_b), b);
        }
        return of_a + of_b;
    }

    // from: where each lot is then: the solid ones kept, the others kept, and the same loose. New storage each time for what is written, and
    // buffers in turn: no driver has to wait for what is being drawn.
    void send(Whence from[4])
    {
        const unsigned turn = buffer_at++ % 4;
        Lot &a = kept.lots[0], &b = kept.lots[1];
        if (a.corners.size() > a.sent || b.corners.size() > b.sent) {
            kept_at = (kept_at + 1) % 3;
            glBindBuffer(GL_ARRAY_BUFFER, kept_buffers[kept_at]);
            gpu_gles_times.corners += unsigned(fill_buffer(a.corners.at, a.corners.size() * sizeof(Vertex), b.corners.at, b.corners.size() * sizeof(Vertex),
                                                           kept.show ? GL_STATIC_DRAW : GL_STREAM_DRAW));
            a.sent = a.corners.size(), b.sent = b.corners.size();
        }
        if (loose[0].corners.size() || loose[1].corners.size()) {
            glBindBuffer(GL_ARRAY_BUFFER, loose_buffers[turn]);
            gpu_gles_times.corners += unsigned(fill_buffer(loose[0].corners.at, loose[0].corners.size() * sizeof(Vertex), loose[1].corners.at,
                                                           loose[1].corners.size() * sizeof(Vertex), GL_STREAM_DRAW));
        }
        // The places of the kept ones that nobody wants now are left out: at the end there is no room for them, at the beginning nothing is written.
        const Lot *const lots[4] = {&a, &b, &loose[0], &loose[1]};
        size_t begin[4], low[4], high[4], all = 0;
        for (int i = 0; i < 4; i++) {
            low[i] = i < 2 ? std::min(lots[i]->low, lots[i]->high) : 0, high[i] = i < 2 ? lots[i]->high : lots[i]->places.size();
            begin[i] = all, all += i ? high[i] : a.corners.size();      // the numbers may go on, see in_one
        }
        glBindBuffer(GL_ARRAY_BUFFER, buffers[turn]);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(all * sizeof(Spot)), nullptr, GL_STREAM_DRAW);
        for (int i = 0; i < 4; i++)
            if (high[i] > low[i]) {
                glBufferSubData(GL_ARRAY_BUFFER, GLintptr((begin[i] + low[i]) * sizeof(Spot)), GLsizeiptr((high[i] - low[i]) * sizeof(Spot)), lots[i]->places.at + low[i]);
                gpu_gles_times.places += unsigned((high[i] - low[i]) * sizeof(Spot));
            }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, orders[turn]);
        const size_t numbers = many ? large_order.size() * 4 : order.size() * 2;
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(numbers), many ? static_cast<const void *>(large_order.data()) : order.data(), GL_STREAM_DRAW);
        gpu_gles_times.numbers += unsigned(numbers);
        for (int i = 0; i < 4; i++) {
            const size_t before = i & 1 ? i < 2 ? a.sent : loose[0].corners.size() : 0;
            from[i] = {buffers[turn], i < 2 ? kept_buffers[kept_at] : loose_buffers[turn], begin[i] * sizeof(Spot), before * sizeof(Vertex)};
        }
        for (GLuint n = 0; n < DRAW_COUNT; n++)
            if (int(n) < (fine ? DRAW_COUNT : DRAW_COUNT - 2))
                glEnableVertexAttribArray(n);
            else
                glDisableVertexAttribArray(n);
    }

    // Which program one of `fronts` takes: 0 the one that has no texture
    static int depth_way(const State &s) { return s.source == FLAT ? 0 : s.source == READY ? 1 : 2 + s.source * 6 + s.dither * 3 + s.way(); }
    // The numbers of the last primitive go to `fronts` as well, if it hides what is behind it.
    void take_front()
    {
        if (!front_open)
            return;
        front_open = false;
        const size_t n = rest.order.size() - front_from;
        if (!n)
            return;
        State s = rest.batches.back().state;    // it may have joined one that takes another program
        s.whole = false;
        if (front_flat)
            s.source = FLAT, s.hard = s.dither = false;
        // Those of all parts of a view are drawn before anything of it is painted: they go on from one part to the next.
        const bool fits = fronts.batches.size() > layers.back().fronts && fronts.batches.back().state.source == s.source && fronts.batches.back().state.hard == s.hard &&
                          fronts.batches.back().state.dither == s.dither;
        if (!fits) {
            fronts.close();
            fronts.batches.push_back({s, fronts.order.size(), 0});
        }
        fronts.batches.back().state.window |= s.window;
        fronts.is_open = true;
        memcpy(fronts.order.more(n), rest.order.at + front_from, n * sizeof *rest.order.at);
    }

    // Whether what waits has to be drawn before something for this target can wait, too. The depths last as long as the target does not change.
    bool no_room(int stage, size_t most) const { return corners_full(most) || no_room_for(stage); }
    bool no_room_for(int stage) const       // however few corners it has
    {
        const bool deep = stage >= 0 && stages[stage].depth;
        const auto elsewhere = [&](const Waiting &p) {
            return !p.batches.empty() && p.batches.back().state.stage != stage && (deep || (p.batches.back().state.stage >= 0 && stages[p.batches.back().state.stage].depth));
        };
        return kept.show != memory.show || number >= Depth::MOST || elsewhere(rest) || elsewhere(solids);
    }

    // Makes ready for a primitive in this state that writes in `area`, which is not empty. solid: it may be drawn as a solid one; exact: it has exact
    // points; most: so many corners it may have
    void start(State want, const Box &area, const GpuStyle &style, bool solid, bool exact, size_t most)
    {
        going = -1, before.holds = false;
        take_front();
        want.stage = stage_of(area);
        if (want.stage < 0) {
            want_picture(area);
            draws_in(area);
        }
        const bool deep = want.stage >= 0 && stages[want.stage].depth;
        want.solid = solid && deep && merge && !want.set_mask && (g_skip_hidden || g_true_depth);     // bit 15 is lost, as with all that is merged
        if (no_room(want.stage, most)) {
            // Only for the many corners: in the middle of a view the rest of it has to know what is nearer already. With smooth
            // edges the chip does not promise to keep the depths from one pass to the next
            halfway = !smooth_fbo && in_view() && !no_room_for(want.stage);
            const Layer open_one = halfway ? layers.back() : Layer();
            submit();
            left = open_one, halfway = false;
        }
        if (!rest.order.size() && !solids.order.size())
            start_corners(most);
        open(want, area, style, solid, exact);
        left.real = false;
        way_now = want, asked_now = solid;
        if (!exact && deep && !in_view() && want.kind != SUB_TEXTURED && !want.set_mask) {
            const Box all = squeezed(want.clip);
            before.holds = FastGles::holds(stages[want.stage].area, all) && !(want.stage && stages[0].live && stages[0].area.meets(all));
            before.want = want, before.solid = solid, before.sky = style.sky, before.merge = merge;
        }
    }
    // Whether start() and open() would do nothing but take the next number. want: as begin() has it, without the target
    bool as_before(const State &want, const GpuStyle &s, bool solid, bool exact, size_t most) const
    {
        const State &w = before.want;
        return before.holds && !exact && w.source == want.source && w.hard == want.hard && w.haze == want.haze && w.kind == want.kind && w.dither == want.dither &&
               !want.set_mask && !s.check_mask && before.solid == solid && before.sky == s.sky && before.merge == merge && same(w.clip, want.clip) && w.width == want.width &&
               w.still == want.still && (w.solid ? solids.is_open : rest.is_open) && (solids.order.size() || rest.order.size()) && number < Depth::MOST &&
               kept.show == memory.show && !corners_full(most);
    }
    // The batch for it, an open one or a new one, when there is room. want.solid may become false. could: it was asked for as a solid one; the area
    // only counts for SUB_TEXTURED
    void open(State &want, const Box &area, const GpuStyle &style, bool could, bool exact)
    {
        noted = false, made_now = 0;
        const bool deep = want.stage >= 0 && stages[want.stage].depth, as_solid = want.solid;
        real = false;
        if (deep)
            want.solid = into_layer(style, exact, want.solid, want.clip, want.width, want.still, solids, rest, fronts, [&] { close(), solids.close(), fronts.close(); });
        // Without smooth edges what is hard has its corners in texels, and the shader for solid ones does not.
        want.whole = as_solid && !want.solid && in_view() && (want.source == READY || smooth_fbo || !want.hard);
        pile = want.solid ? &solids : &rest;
        if (want.solid && !in_view())
            number++;
        depth_now = deep ? depth_without(style.sky, want.solid) : 0;
        front_open = real && !style.semi && !want.solid, front_flat = !style.textured || could, front_from = rest.order.size();
        if (want.solid) {
            texels = smooth_fbo;
            if (solids.is_open) {
                State &s = solids.batches.back().state;
                if (s.dither == want.dither && !memcmp(&s.clip, &want.clip, sizeof s.clip) && s.width == want.width && s.still == want.still && s.source == want.source &&
                    join_haze(s.haze, want.haze))
                    return;
            }
            solids.close();
            solids.batches.push_back({want, solids.order.size(), 0});
            solids.is_open = true;
            return;
        }
        bool fits = rest.is_open;
        if (fits) {
            State &s = rest.batches.back().state;
            fits = s.stage == want.stage && s.dither == want.dither && s.set_mask == want.set_mask && !memcmp(&s.clip, &want.clip, sizeof s.clip) && s.width == want.width && s.still == want.still &&
                   (s.source == want.source || s.source == FLAT || want.source == FLAT);
            if (want.kind == SUB_TEXTURED)
                for (const Box &b : boxes)
                    fits = fits && !b.meets(area);
            // What is plain may go along with what is hard: draws cost too. The other way round all of the open one would become hard, and that shader is
            // many times as long, also for what has no texture. Without smooth edges the short one has 16 bits only: there it stays with the hard one.
            fits = fits && (s.hard || !want.hard || (s.source == FLAT && !smooth_fbo));
            // Of the sky there are many pixels; the few polygons of a car that come before a wheel are not worth a draw.
            fits = fits && (want.whole || !s.whole || (!style.sky && rest.order.size() - rest.batches.back().first < FEW_WHOLE));
            fits = fits && join(s.kind, want.kind) && join_haze(s.haze, want.haze);
            if (fits)
                s.source = std::max(s.source, want.source), s.hard |= want.hard, s.mixed |= want.mixed, s.whole &= want.whole;
        }
        if (!fits) {
            close();
            rest.batches.push_back({want, rest.order.size(), 0});
            rest.is_open = true;
        }
        if (want.kind == SUB_TEXTURED)
            boxes.push_back(area);
        texels = smooth_fbo || rest.batches.back().state.hard;       // READY does not ask
    }

    static constexpr size_t FEW_WHOLE = 90;     // numbers
    static constexpr size_t FEW = 64, MANY = 32768;
    // How many corners a triangle may have at most: with a texture window it may come in pieces of 8 x 8 texels.
    size_t most_of(const GpuStyle &s) const
    {
        if (!s.textured || !(s.window_mask_x | s.window_mask_y))
            return FEW;
        const Axis u(s.window_mask_x, s.window_x), v(s.window_mask_y, s.window_y);
        if (!(u.mask || v.mask) || (smooth_fbo && u.one() && v.one()))
            return FEW;
        const auto parts = [](const Axis &a) { return a.mask ? size_t(256 / a.size + 1) : 1; };
        return std::min(parts(u) * parts(v) * 180, MANY);       // up to 12 triangles, each with up to 5 in a part
    }
    Box squeezed(Box area) const        // where it comes to
    {
        if (width != 1) {
            area.x0 = std::max(int(floorf(still + (float(area.x0) - still) * width)), 0);
            area.x1 = std::min(int(ceilf(still + (float(area.x1) - still) * width)), VRAM_W);
        }
        return area;
    }
    static Source source_of(const GpuStyle &s, bool ready) { return !s.textured ? FLAT : ready ? READY : s.depth == 2 ? DIRECT : INDEXED; }
    // Makes ready for one of the game's that writes in `area`; false if it can write nothing. exact: it has exact points; most: so many corners it may have
    bool begin(const GpuStyle &s, Box area, uint8_t how, uint32_t haze = 0, bool ready = false, bool solid = false, bool exact = false, size_t most = 0)
    {
        State want;
        want.hard = s.textured && how, want.mixed = how & MIXED;
        want.haze = haze;
        want.clip = clip_of(s);
        area = area.cut(want.clip);
        if (area.empty())
            return false;
        want.width = width, want.still = still;
        area = squeezed(area);
        if (area.empty())
            return false;
        if (s.check_mask) {
            static bool told = false;
            if (!told)
                port_log("gpu_gles2: bit 15 is not tested");
            told = true;
        }
        if (s.set_mask || s.check_mask)
            stop_merging("the mask");
        want.kind = kind_in_part(s, merge);
        want.source = source_of(s, ready);
        want.dither = !full && s.dither && !s.raw_texture;
        want.set_mask = s.set_mask;
        if (!most)
            most = ready ? FEW : most_of(s);
        if (as_before(want, s, solid, exact, most)) {
            noted = false, made_now = 0;
            number += before.want.solid;
            depth_now = depth_without(s.sky, before.want.solid);
            return true;
        }
        start(want, area, s, solid, exact, most);
        return true;
    }

    // ---- shown again, all at once ------------------------------------------------------
    // As in gpu_gles.cpp, only that here the solid corners and the others are apart, and a draw takes another program for some.
    bool quick() const override { return hidden.on && g_true_depth && merge && readies && !no_stages; }

    bool era_holds() const { return era && era_round == kept.round && era_news == news && era_moves == moves && era_merge == merge; }
    // Notes how the part of a polygon went that has just been put, if it goes the same way wherever it is. Of what is seen through only the depths
    // change with the place, see slack_of(). memo: the one that knows its corners
    void note_plan(const GpuStyle &s, const GpuMemo *memo, int count)
    {
        GpuPlan *const plan = memory.plan;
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
        const WayKey key(s, w.kind, look_of(w.source, w.hard, w.mixed, w.dither), w.haze, asked_now, w.clip, w.width, w.still);
        size_t n = all_ways.size();
        while (n > 0 && !(all_ways[n - 1].key == key && all_ways[n - 1].want.solid == way_now.solid && all_ways[n - 1].want.stage == way_now.stage))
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
        plan->parts = halves ? 2 : 1;
        plan->first[half] = memo->first[half], plan->state[half] = uint16_t(way), plan->count[half] = uint8_t(count);
    }
    static unsigned look_of(Source source, bool hard, bool mixed, bool dither) { return unsigned(source) | unsigned(hard) << 2 | unsigned(mixed) << 3 | unsigned(dither) << 4; }
    // The way that begin() would find for a polygon with exact points of which some is to be seen, if there has been one like it and nothing is to
    // be drawn before it; else -1.
    int way_for(const GpuStyle &s, uint8_t how, uint32_t haze, bool solid)
    {
        if (memory.check || s.set_mask || s.check_mask || s.flat || !quick() || !era_holds() || kept.show != memory.show || corners_full(FEW))
            return -1;
        const WayKey key(s, kind_in_part(s, merge), look_of(source_of(s, true), s.textured && how, how & MIXED, !full && s.dither && !s.raw_texture), haze, solid, clip_of(s), width, still);
        if (going >= 0 && all_ways[size_t(going)].key == key)
            return going;
        for (size_t n = all_ways.size(); n-- > 0;)
            if (all_ways[n].key == key && goes_on(all_ways[n]))
                return int(n);
        return -1;
    }
    // In place of begin(), after depths_of()
    void go(const GpuStyle &s, int way)
    {
        gpu_gles_times.went_on++;
        if (way == going) {
            noted = false, made_now = 0;
            if (s.semi)
                slack_of(s);
            return;
        }
        go_on(all_ways[size_t(way)], s);
        going = way;
    }
    void go_on(const Way &w, const GpuStyle &s)
    {
        before.holds = false;
        take_front();
        if (!rest.order.size() && !solids.order.size())
            start_corners(FEW);
        State want = w.want;
        open(want, want.clip, s, w.asked, true);
    }
    // Whether open() can go on there with nothing to be drawn or found out before
    bool goes_on(const Way &w)
    {
        const State &s = w.want;
        const Box to = squeezed(s.clip);
        for (int i = 0; i <= s.stage; i++)
            if ((stages[i].live && holds(stages[i].area, to)) != (i == s.stage))
                return false;
        return s.width == width && s.still == still && stages[s.stage].depth && !no_room(s.stage, FEW) && (rest.order.size() || solids.order.size() || stay_corners(FEW));
    }

    int again(const GpuHow *how, const GpuCorners *at, const GpuPlan *plans, int from, int to) override
    {
        if (!quick() || !era_holds() || kept.show != memory.show)
            return from;
        going = -1;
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
                    go_on(w, w.style);
                } else if (w.style.semi) {
                    slack_of(w.style);
                }
                gpu_gles_times.again += unsigned(count);
                Spot *const places = kept_ones(p.first[k], count);      // of the solid ones or the others, as `pile` is
                for (int c = 0; c < count; c++)
                    places[c] = {{x[c] * large, y[c] * large, z[c] / 65536.0f, depth_of(z[c])}};
                for (int c = 1; w.style.glow && c < count; c++)
                    places[c].pos[3] = depth_out(z[c]);
            }
        }
        return i;
    }

    // ---- textures of a primitive -------------------------------------------------------
    struct Texture {
        Axis u = {0, 0}, v = {0, 0};
        float x = 0, y = 0, w = 1, h = 1;       // the page in its texture
        int clut = 0;
        int u0 = 0, v0 = 0, u1 = 255, v1 = 255; // what the primitive has of it, before the window
        uint8_t how = 0;
    };

    void want_texels(const Box &b)
    {
        if (drawn.any(b)) {
            stop_merging("a texture that was drawn");      // from now on bit 15 of what is drawn counts
            want_memory(b);
        }
    }

    // What was found out lately. It holds as long as vram has nothing new and nothing has been drawn where nothing was (`news`), and the CLUT is where
    // it was. That is so for all that is shown again.
    struct Wanted {
        uint64_t key = 0;
        uint32_t part = 0, news = 0, owner = 0;
        Texture t;
    };
    static constexpr size_t WANTED = 1024;      // a power of 2
    std::vector<Wanted> wanted = std::vector<Wanted>(WANTED);

    // The texels u0..u1 x v0..v1, inclusive, have to be there.
    Texture want_texture(const GpuStyle &s, int u0, int v0, int u1, int v1) { return want_texture(s, u0, v0, u1, v1, Piece(look_key(s), u0, v0, u1, v1)); }
    Texture want_texture(const GpuStyle &s, int u0, int v0, int u1, int v1, const Piece &k)
    {
        if (s.depth == 2 || ((u0 | v0 | u1 | v1) & ~255))
            return find_texture(s, u0, v0, u1, v1);
        Wanted &w = wanted[size_t(k.number >> 48) & (WANTED - 1)];
        if (w.key != k.key || w.part != k.part || w.news != news || places[size_t(w.t.clut)].owner != w.owner) {
            w.t = find_texture(s, u0, v0, u1, v1);
            w.key = k.key, w.part = k.part, w.news = news, w.owner = places[size_t(w.t.clut)].owner;
        }
        return w.t;
    }
    Texture find_texture(const GpuStyle &s, int u0, int v0, int u1, int v1)
    {
        Texture t;
        t.u = Axis(s.window_mask_x, s.window_x);
        t.v = Axis(s.window_mask_y, s.window_y);
        t.u0 = u0, t.v0 = v0, t.u1 = u1, t.v1 = v1;
        places_of(s, t.u, t.v, u0, v0, u1, v1, [&](const Box &b) { want_texels(b); });
        places_of(s, t.u, t.v, u0, v0, u1, v1, [&](const Box &b) { view(s.depth, b); });
        if (s.depth == 2) {
            t.x = s.page_x, t.y = s.page_y, t.w = VRAM_W, t.h = VRAM_H;
        } else {
            t.w = t.h = INDEX_SIZE;
            t.x = float(s.depth ? s.page_x * 2 : s.page_x * 4 % INDEX_SIZE);
            t.y = float(s.page_y + (s.depth ? 1024 : s.page_x / (VRAM_W / 2) * 512));
            t.clut = clut(s);
        }
        return t;
    }

    // Of exact points, with a texture that is ready
    void ready_polygon(const GpuStyle &s, const GpuVertex *v, int count, const Box &box, bool seen, const GpuTexels &shown, const Ready &r, const Sought &piece_of)
    {
        const bool held = remembers();
        GpuStyle style = s;
        style.semi = s.semi && (r.all15 || r.some15);       // only texels with bit 15 are semi-transparent
        const bool soft_edge = holes && s.holes, solid = hidden.on && !style.semi && all_drawn(s, shown);
        Vertex m = {};
        m.style[0] = 255, m.style[1] = style.semi ? 255 : 0, m.style[2] = s.blend == 0 ? 255 : s.blend == 3 ? 128 : 0;
        m.clut[0] = r.all15 ? 255 : r.some15 ? 128 : 0, m.clut[1] = soft_edge ? 255 : 0;
        m.bounds[0] = uint8_t((r.u1 - r.u0 + 1) / READY_STEP), m.bounds[2] = uint8_t(shown.u1 - shown.u0), m.bounds[3] = uint8_t(shown.v1 - shown.v0);
        m.origin[0] = uint16_t(r.x + shown.u0 - r.u0), m.origin[1] = uint16_t(r.y + shown.v0 - r.v0);
        m.uv[0] = float(r.x - r.u0) + 0.5f, m.uv[1] = float(r.y - r.v0) + 0.5f;
        if (!r.partly)
            found_out(piece_of, &m, sizeof m, style.semi, solid);
        if (!r.partly && memory.place && !memory.check) {
            remember_now(&m, sizeof m, style.semi, solid);
        } else if (!r.partly && memory.place) {
            GpuMemo now;
            now.there = true, now.semi = style.semi, now.solid = solid, now.news = news, now.moves = moves;
            static_assert(sizeof m <= sizeof now.model, "");
            memset(now.model, 0, sizeof now.model);
            memcpy(now.model, &m, sizeof m);
            remember(now);
        } else if (memory.check && remembers()) {
            mistaken("its texture is not ready");
        }
        ready_corners(style, v, count, box, seen, m, solid, !r.partly, false, held && memory.check);
    }
    // The same of one that is remembered
    void known_polygon(const GpuStyle &s, const GpuVertex *v, int count, const Box &box, bool seen)
    {
        GpuStyle style = s;
        style.semi = memory.place->semi;
        Vertex m;
        memcpy(&m, memory.place->model, sizeof m);
        memory.known++;
        ready_corners(style, v, count, box, seen, m, hidden.on && memory.place->solid, true, true, false);
    }
    // And of one like which there has been another
    void found_polygon(const GpuStyle &s, const GpuVertex *v, int count, const Box &box, bool seen, const Found &like)
    {
        GpuStyle style = s;
        style.semi = like.semi;
        Vertex m;
        memcpy(&m, like.model, sizeof m);
        const bool solid = hidden.on && like.solid;
        if (memory.place)
            remember_now(&m, sizeof m, style.semi, solid);
        ready_corners(style, v, count, box, seen, m, solid, true, false, false);
    }
    // m: what its corners have in common, and in uv where the texture's first texel would be, in texels
    void make_ready_corners(const GpuStyle &s, const GpuVertex *v, int count, Vertex m, Vertex *made) const
    {
        const float ONE = 1.0f / float(ready_size);
        const float to_u = m.uv[0], to_v = m.uv[1];
        for (int i = 0; i < count; i++) {
            m.uv[0] = (v[i].fine_u() + to_u) * ONE, m.uv[1] = (v[i].fine_v() + to_v) * ONE;
            m.colour[0] = s.raw_texture ? 128 : v[i].r, m.colour[1] = s.raw_texture ? 128 : v[i].g, m.colour[2] = s.raw_texture ? 128 : v[i].b;
            m.style[3] = v[i].haze;
            made[i] = m;
        }
    }
    // seen: it is to be drawn now, else its corners are only kept; plain: nothing about its texture has to be found out again; known: it is
    // remembered, and all of its corners but the places are what they were; check: whether that is so
    void ready_corners(const GpuStyle &s, const GpuVertex *v, int count, const Box &box, bool seen, const Vertex &m, bool solid, bool plain, bool known, bool check)
    {
        const auto make = [&](Vertex *into) { make_ready_corners(s, v, count, m, into); };
        if (!seen) {
            noted = false;
            keep(count, solid && merge && !s.set_mask && (g_true_depth ? !s.sky && s.page_y < 256 : g_skip_hidden), make);
            return;
        }
        whole_polygon(s, v, count, box, uint8_t(SMOOTH | (m.clut[1] ? HOLES : 0) | (s.semi && m.clut[0] == 128 ? MIXED : 0)), solid, plain, known, check, make);
    }
    // Of exact points and drawn in one piece, with a texture that is ready or none. make(Vertex *): writes its corners
    template <class Make>
    void whole_polygon(const GpuStyle &s, const GpuVertex *v, int count, const Box &box, uint8_t how, bool solid, bool plain, bool known, bool check, Make make)
    {
        depths_of(v, count);
        const uint32_t haze = better.haze ? haze_of(s, v, count) : 0;
        const int way = plain ? way_for(s, how, haze, solid) : -1;
        gpu_gles_times.alone++;
        if (way >= 0)
            go(s, way);
        else if (!begin(s, box, how, haze, s.textured, solid, true))
            return;
        GpuMemo *const its = memory.place ? memory.place : halves;
        Spot *to;
        if (known && has_kept(memory.place, count)) {
            gpu_gles_times.again += unsigned(count);
            to = kept_ones(memory.place->first[half], count);
        } else if (!memory.check && (!kept.show || kept.filling) && !has_kept(its, count)) {        // lay() would do the same, by way of a copy
            gpu_gles_times.made += unsigned(count);
            to = kept_ones(keep(count, pile == &solids, make), count);
        } else {
            Vertex made[4];
            make(made);
            if (check && has_kept(memory.place, count) && !is_kept(memory.place, made, count))
                mistaken("its corners");
            to = lay(made, count);
        }
        put_at(to, v, count);
        for (int i = 1; s.glow && i < count; i++)
            to[i].pos[3] = depth_out(v[i].exact.z);
        memory.drew++;
        if (way < 0) {
            if (plain)
                note_plan(s, its, count);
        } else if (memory.plan && has_kept(its, count)) {
            note_way(memory.plan, its, way, count);
        }
    }
    void put_at(Spot *to, const GpuVertex *v, int count) const
    {
        const float large = float(scale);
        for (int i = 0; i < count; i++)
            to[i] = {{v[i].exact.x * large, v[i].exact.y * large, v[i].exact.z / 65536.0f, depth_of(v[i].exact.z)}};
    }

    // Of exact points, without a texture
    void flat_polygon(const GpuStyle &s, const GpuVertex *v, int count, const Box &box, bool seen)
    {
        const auto make = [&](Vertex *into) {
            Vertex m = model(s, Texture());
            m.uv[0] = m.uv[1] = 0.5f;
            if (s.glow)
                m.clut[1] = 255;
            for (int i = 0; i < count; i++) {
                if (s.glow)
                    m.uv[0] = v[i].fine_u() / GLOW_RIM, m.uv[1] = v[i].fine_v() / GLOW_RIM;
                m.colour[0] = v[i].r, m.colour[1] = v[i].g, m.colour[2] = v[i].b;
                m.style[3] = v[i].haze;
                into[i] = m;
            }
        };
        if (!seen) {
            noted = false;
            keep(count, false, make);
            return;
        }
        whole_polygon(s, v, count, box, 0, false, true, false, false, make);
    }

    static Vertex model(const GpuStyle &s, const Texture &t)
    {
        Vertex m = {};
        m.style[0] = s.textured ? 255 : 0;
        m.style[1] = s.semi ? 255 : 0;
        m.style[2] = s.blend == 0 ? 255 : s.blend == 3 ? 128 : 0;
        m.clut[0] = uint8_t(t.clut % 16 * 16);
        m.clut[1] = uint8_t(t.clut / 16);
        m.clut[2] = m.clut[3] = 255;
        m.colour[3] = t.how;
        m.bounds[0] = uint8_t(t.u0), m.bounds[1] = uint8_t(t.v0), m.bounds[2] = uint8_t(t.u1), m.bounds[3] = uint8_t(t.v1);
        m.origin[0] = uint16_t(t.x), m.origin[1] = uint16_t(t.y);
        return m;
    }

    static void paint(Vertex &m, const GpuStyle &s, float r, float g, float b)
    {
        const bool raw = s.textured && s.raw_texture;       // times 128 / 128
        m.colour[0] = raw ? 128 : uint8_t(r + 0.5f), m.colour[1] = raw ? 128 : uint8_t(g + 0.5f), m.colour[2] = raw ? 128 : uint8_t(b + 0.5f);
    }

    // ---- primitives ------------------------------------------------------------------
    struct Corner {
        float x, y, w, u, v, r, g, b, haze;
    };

    // Between two corners as the depth has it. The same whichever comes first, so that neighbours are cut alike.
    static Corner between(const Corner &a, const Corner &b, float Corner::*what, float at)
    {
        if (b.x < a.x || (b.x == a.x && b.y < a.y))
            return between(b, a, what, at);
        const float t = (at - a.*what) / (b.*what - a.*what);
        auto mix = [t](float p, float q) { return p + (q - p) * t; };
        Corner c;
        c.w = mix(a.w, b.w);
        c.x = mix(a.x * a.w, b.x * b.w) / c.w, c.y = mix(a.y * a.w, b.y * b.w) / c.w;
        c.u = mix(a.u, b.u), c.v = mix(a.v, b.v);
        c.r = mix(a.r, b.r), c.g = mix(a.g, b.g), c.b = mix(a.b, b.b), c.haze = mix(a.haze, b.haze);
        c.*what = at;
        return c;
    }

    // The corners of a triangle and of what is left of it when it is cut, along four lines at most. Each adds one, or a few by rounding.
    struct Few {
        Corner at[16];
        size_t count = 0;
        Few() {}
        explicit Few(const Corner c[3]) : count(3) { std::copy(c, c + 3, at); }
        Corner *begin() { return at; }
        Corner *end() { return at + count; }
    };
    // What of a polygon has its u or v on one side of a line
    static Few side(const Few &from, float Corner::*what, float at, bool above)
    {
        Few to;
        for (size_t i = 0; i < from.count; i++) {
            const Corner &a = from.at[i], &b = from.at[i + 1 < from.count ? i + 1 : 0];
            const float da = above ? a.*what - at : at - a.*what, db = above ? b.*what - at : at - b.*what;
            if (da >= 0)
                to.at[to.count++] = a;
            if ((da > 0 && db < 0) || (da < 0 && db > 0))
                to.at[to.count++] = between(a, b, what, at);
        }
        return to;
    }

    // Three of them make a triangle.
    void corner(Vertex &m, const GpuStyle &s, const Texture &t, const Corner &c, float du, float dv)
    {
        if (texels)
            m.uv[0] = c.u + du, m.uv[1] = c.v + dv;
        else
            m.uv[0] = (t.x + c.u + du) / t.w, m.uv[1] = (t.y + c.v + dv) / t.h;
        paint(m, s, c.r, c.g, c.b);
        m.style[3] = uint8_t(c.haze + 0.5f);
        corners_made[made_now] = m;
        places_made[made_now] = {{c.x, c.y, c.w, depth_of(c.w * 65536.0f)}};
        if (++made_now == 3) {
            memcpy(lay(corners_made, 3), places_made, sizeof places_made);
            made_now = 0;
        }
    }

    static void colour(Corner c[3], const GpuVertex v[3])
    {
        for (int i = 0; i < 3; i++)
            c[i].r = float(v[i].r), c[i].g = float(v[i].g), c[i].b = float(v[i].b), c[i].haze = float(v[i].haze);
    }
    // The three of a triangle that is not cut. own: as in pieces()
    void corners(const Vertex &m, const GpuStyle &s, const Texture &t, Corner c[3], const GpuVertex *own, float du, float dv)
    {
        if (has_kept(memo(), 3)) {
            if (own)
                colour(c, own);
            Vertex one = m;
            for (int i = 0; i < 3; i++)
                corner(one, s, t, c[i], du, dv);
            return;
        }
        Vertex *into;
        Spot *const to = room_for(3, into);
        for (int i = 0; i < 3; i++) {
            Vertex &one = into[i];
            one = m;
            if (texels)
                one.uv[0] = c[i].u + du, one.uv[1] = c[i].v + dv;
            else
                one.uv[0] = (t.x + c[i].u + du) / t.w, one.uv[1] = (t.y + c[i].v + dv) / t.h;
            if (!own) {
                paint(one, s, c[i].r, c[i].g, c[i].b);
                one.style[3] = uint8_t(c[i].haze + 0.5f);
            } else {
                const bool raw = s.textured && s.raw_texture;
                one.colour[0] = raw ? 128 : own[i].r, one.colour[1] = raw ? 128 : own[i].g, one.colour[2] = raw ? 128 : own[i].b;
                one.style[3] = own[i].haze;
            }
            to[i] = {{c[i].x, c[i].y, c[i].w, real ? depth_of(c[i].w * 65536.0f) : depth_now}};
        }
    }

    // Any polygon, as triangles
    void pieces(const GpuStyle &s, const Texture &t, const Few &all)
    {
        for (size_t i = 2; i < all.count; i++) {
            Corner c[3] = {all.at[0], all.at[i - 1], all.at[i]};
            pieces(s, t, c, nullptr);
        }
    }

    // u and v of the corners are such that the texel at a point is the whole part of them there. own: the colours are these and not in c yet
    void pieces(const GpuStyle &s, const Texture &t, Corner c[3], const GpuVertex *own)
    {
        Vertex m = model(s, t);
        if (s.textured)
            line_used[t.clut / 16] = submitted;
        if (!s.textured || !(t.u.mask | t.v.mask))
            return corners(m, s, t, c, own, 0, 0);
        auto parts = [&](const Axis &a, float Corner::*what, int &from, int &to) {
            from = to = 0;
            if (!a.mask)
                return;
            from = int(floorf(std::min({c[0].*what, c[1].*what, c[2].*what}) / float(a.size)));
            to = std::max(int(ceilf(std::max({c[0].*what, c[1].*what, c[2].*what}) / float(a.size))) - 1, from);
        };
        int u0, u1, v0, v1;
        parts(t.u, &Corner::u, u0, u1);
        parts(t.v, &Corner::v, v0, v1);
        if (texels && t.u.one() && t.v.one() && (u0 != u1 || v0 != v1)) {       // the shader does the window
            pile->batches.back().state.window = true;
            m.clut[2] = uint8_t(t.u.size - 1), m.clut[3] = uint8_t(t.v.size - 1);
            m.origin[0] = uint16_t(m.origin[0] + t.u.offset), m.origin[1] = uint16_t(m.origin[1] + t.v.offset);
            return corners(m, s, t, c, own, 0, 0);
        }
        auto moved = [](const Axis &a, int part) { return float(a.start(part) - part * a.size); };
        auto bound = [&](int i, int j) {            // what of the primitive is in this part, where it is then
            const int du = int(moved(t.u, i)), dv = int(moved(t.v, j));
            m.bounds[0] = uint8_t(std::max(t.u0, i * t.u.size) + du), m.bounds[2] = uint8_t(std::min(t.u1, (i + 1) * t.u.size - 1) + du);
            m.bounds[1] = uint8_t(std::max(t.v0, j * t.v.size) + dv), m.bounds[3] = uint8_t(std::min(t.v1, (j + 1) * t.v.size - 1) + dv);
        };
        if (u0 == u1 && v0 == v1) {
            bound(u0, v0);
            return corners(m, s, t, c, own, moved(t.u, u0), moved(t.v, v0));
        }
        if (own)
            colour(c, own);
        const Few whole(c);
        for (int i = u0; i <= u1; i++) {
            const Few column = side(side(whole, &Corner::u, float(i * t.u.size), true), &Corner::u, float((i + 1) * t.u.size), false);
            for (int j = v0; j <= v1 && column.count > 2; j++) {
                const Few part = side(side(column, &Corner::v, float(j * t.v.size), true), &Corner::v, float((j + 1) * t.v.size), false);
                bound(i, j);
                for (size_t k = 2; k < part.count; k++)
                    for (size_t n : {size_t(0), k - 1, k})
                        corner(m, s, t, part.at[n], moved(t.u, i), moved(t.v, j));
            }
        }
    }

    // u along x, or v along y, of a flat picture, see is_flat(). What is drawn texel for pixel has the texel of the PS1's pixel over all of it:
    // true, and u is right. What is stretched has over the PS1's last pixel the texel of that, and not the one after, which is something else in
    // VRAM: false, and where that pixel begins, and its u. cut: it has to be cut off for that. A polygon of the world is flat only by chance, and most
    // that are so are small and far: where the texture is made so much smaller that no pixel comes to that texel, it is drawn like those beside it.
    // Squeezed, the last pixel may lie anywhere before the end, and would come to it all the same: there such a one ends half a texel earlier. With smooth
    // edges its middle may even lie beyond the end, so that texel is not among the polygon's own. after: 1 if it is the greatest of them, -1 if the least.
    struct Last {
        bool cut = false;
        int after = 0;
        float from = 0, texel = 0;
    };
    bool flat_axis(const GpuVertex v[3], int16_t GpuVertex::*place, uint8_t GpuVertex::*texel, Corner c[3], float Corner::*what, float beside, bool world,
                   bool squeezed, Last &last) const
    {
        const GpuVertex *a = &v[0], *b = &v[0];
        for (int i = 1; i < 3; i++) {
            if (v[i].*place < a->*place)
                a = &v[i];
            if (v[i].*place > b->*place)
                b = &v[i];
        }
        const int size = b->*place - a->*place, steps = b->*texel - a->*texel;
        float at_a = float(a->*texel) + 0.5f, at_b = float(b->*texel) + 0.5f;
        if (std::abs(steps) != size) {
            const bool smaller = world && std::abs(steps) * 16 > size * scale * 9;      // more than half a texel for a pixel, and what straighten() adds
            last.cut = scale > 1 && !smaller;
            last.after = !smaller || !squeezed ? 0 : steps > 0 ? 1 : -1;
            for (int i = 0; i < 3 && last.after; i++)
                if (v[i].*place == b->*place)
                    c[i].*what -= 0.51f * float(last.after);
            last.from = float((b->*place - 1) * scale) + 0.5f - beside;
            last.texel = at_a + float(steps) * float(size - 1) / float(size) + 1.0f / 256;
            return false;
        }
        const float move = 0.5f - (0.5f - beside) / float(scale);       // so that the pixels are asked in the middle of their part of the texel
        at_a += steps > 0 ? -move : move, at_b += steps > 0 ? -move : move;
        for (int i = 0; i < 3; i++)
            c[i].*what = v[i].*place == a->*place ? at_a : at_b;
        return true;
    }

    // The pixels of a triangle with whole coordinates are a little beside where they are asked: this puts u or v right. And a little more, so
    // that what is right between two texels is the second one with any chip's rounding, as with the PS1's.
    void straighten(Corner c[3], float Corner::*what) const
    {
        const float x1 = c[1].x - c[0].x, y1 = c[1].y - c[0].y, x2 = c[2].x - c[0].x, y2 = c[2].y - c[0].y;
        const float d1 = c[1].*what - c[0].*what, d2 = c[2].*what - c[0].*what;
        const float off = (d1 * (y2 * beside_x - x2 * beside_y) + d2 * (x1 * beside_y - y1 * beside_x)) / (x1 * y2 - x2 * y1);
        for (int i = 0; i < 3; i++)
            c[i].*what += 1.0f / 256 - off;
    }

    // Of exact points, the box around them. seen: false if nothing of it is to be seen; empty if it is not to be kept either
    Box exact_box(const GpuStyle &s, const GpuVertex *v, int count, bool &seen) const
    {
        float x0 = v[0].exact.x, y0 = v[0].exact.y, x1 = x0, y1 = y0;
        for (int i = 1; i < count; i++) {
            const Exact &e = v[i].exact;
            x0 = std::min(x0, e.x), x1 = std::max(x1, e.x), y0 = std::min(y0, e.y), y1 = std::max(y1, e.y);
        }
        const Box box = {int(floorf(x0)), int(floorf(y0)), int(ceilf(x1)) + 1, int(ceilf(y1)) + 1};
        const float large = float(scale);
        const Box clip = clip_of(s);
        seen = box.meets(clip) && (smooth_fbo || width != 1 || !between_pixels(x0 * large, y0 * large, x1 * large, y1 * large));
        // It may come into the picture while that is shown again: then its corners are there already. Or onto a pixel: a shadow is made of many pieces, and
        // those far away are lower than one. As loose ones, one here and one there, they would part the draws.
        constexpr int ASIDE = 20, ABOVE = 8;
        if (!seen && (!memory.first || !memory.place || (s.textured && !readies) || !kept.show || kept.show != memory.show || corners_full(FEW) || s.set_mask ||
                      s.check_mask || !box.meets({clip.x0 - ASIDE, clip.y0 - ABOVE, clip.x1 + ASIDE, clip.y1 + ABOVE})))
            return {0, 0, 0, 0};
        return box;
    }

    void quad(const GpuStyle &s, const GpuVertex v[4]) override
    {
        if (v[0].exact.z > 0 && (!s.textured || readies)) {
            memory.asked++;
            if (memory.expect)
                compare_places(v, 4, 0);
            bool seen;
            const Box box = exact_box(s, v, 4, seen);
            if (box.empty())
                return;
            if (!s.textured)
                return flat_polygon(s, v, 4, box, seen);
            if (!memory.check && remembers())       // only one that was drawn in one piece is remembered
                return known_polygon(s, v, 4, box, seen);
            const GpuTexels shown(v, s.flat), other(v + 1, s.flat);
            if (shown.u0 == other.u0 && shown.v0 == other.v0 && shown.u1 == other.u1 && shown.v1 == other.v1) {
                const Sought piece_of = sought(s, shown);
                if (const Found *like = find(piece_of))
                    return found_polygon(s, v, 4, box, seen, *like);
                if (const Ready *r = make_ready(s, shown))
                    return ready_polygon(s, v, 4, box, seen, shown, *r, piece_of);
            }
            if (!seen)
                return;
            if (memory.check && remembers())
                mistaken("it is in two pieces");
        }
        halves = memory.place, memory.place = nullptr;
        const uint64_t key = look_key(s);
        triangle(s, v, key);
        half = 1;
        triangle(s, v + 1, key);
        halves = nullptr, half = 0;
    }

    void triangle(const GpuStyle &s, const GpuVertex v[3]) override { triangle(s, v, look_key(s)); }
    void triangle(const GpuStyle &s, const GpuVertex v[3], uint64_t key)
    {
        const bool exact = v[0].exact.z > 0;
        bool seen = true;
        Box box;
        if (exact) {
            memory.asked++;
            if (memory.expect)
                compare_places(v, 3, half);
            box = exact_box(s, v, 3, seen);
            if (box.empty())
                return;
            if (!s.textured)
                return flat_polygon(s, v, 3, box, seen);
            if (!memory.check && remembers())
                return known_polygon(s, v, 3, box, seen);
        } else {
            if ((v[1].x - v[0].x) * (v[2].y - v[0].y) == (v[1].y - v[0].y) * (v[2].x - v[0].x))
                return;
            box = {std::min({v[0].x, v[1].x, v[2].x}), std::min({v[0].y, v[1].y, v[2].y}), std::max({v[0].x, v[1].x, v[2].x}) + 1, std::max({v[0].y, v[1].y, v[2].y}) + 1};
            if (box.x1 - box.x0 > VRAM_W || box.y1 - box.y0 > VRAM_H)
                return;         // the hardware draws nothing of these
        }
        if (seen && !box.meets(clip_of(s)))
            return;
        Texture t;
        const GpuTexels shown(v, s.flat);
        if (exact && s.textured && readies) {
            const Sought piece_of = sought(s, shown);
            if (const Found *like = find(piece_of))
                return found_polygon(s, v, 3, box, seen, *like);
            if (const Ready *r = make_ready(s, shown))
                return ready_polygon(s, v, 3, box, seen, shown, *r, piece_of);
        }
        if (!seen)
            return;
        const Piece piece(key, shown.u0, shown.v0, shown.u1, shown.v1);
        if (s.textured)
            t = want_texture(s, shown.u0, shown.v0, shown.u1, shown.v1, piece);
        if (sharp && s.sharp) {         // of what is drawn texel for pixel the last one is not the picture's
            const auto backwards = [&](int16_t GpuVertex::*place, uint8_t GpuVertex::*texel) {
                const GpuVertex &a = v[0], &b = v[1].*place != a.*place ? v[1] : v[2];
                return (b.*place > a.*place) != (b.*texel > a.*texel);
            };
            (backwards(&GpuVertex::x, &GpuVertex::u) ? t.u0 : t.u1) += backwards(&GpuVertex::x, &GpuVertex::u) ? 1 : -1;
            (backwards(&GpuVertex::y, &GpuVertex::v) ? t.v0 : t.v1) += backwards(&GpuVertex::y, &GpuVertex::v) ? 1 : -1;
        }
        GpuStyle style = s;
        style.semi = s.semi && !(s.textured && without15(s, shown, piece));     // as in ready_polygon()
        t.how = uint8_t(exact ? (soft ? SMOOTH : 0) | (holes && s.holes ? HOLES : 0) : sharp && s.sharp ? SHARP : 0);
        // of those that are not ready the ones without smooth texels: the shader for solid ones takes a texel as it is
        const bool solid = hidden.on && s.textured && !style.semi && !(t.how & (SMOOTH | SHARP)) && all_drawn(s, shown, piece);
        if (exact)
            depths_of(v, 3);
        if (!begin(style, box, t.how, better.haze ? haze_of(s, v) : 0, false, solid, exact))
            return;
        memory.drew += exact;
        Corner c[3];
        for (int i = 0; i < 3; i++) {
            c[i].w = 1, c[i].u = v[i].fine_u() + 0.5f, c[i].v = v[i].fine_v() + 0.5f;
            if (exact) {
                c[i].x = v[i].exact.x * float(scale), c[i].y = v[i].exact.y * float(scale);
                // The same for every triangle that has this vertex: else GL may round its place differently in two of them and leave a hole.
                c[i].w = v[i].exact.z / 65536.0f;
            } else {
                c[i].x = float(v[i].x * scale) + 0.5f - beside_x, c[i].y = float(v[i].y * scale) + 0.5f - beside_y;
            }
        }
        if (!exact && s.textured) {
            const bool flat = is_flat(v);
            Last right, bottom;
            const bool u_right = flat && flat_axis(v, &GpuVertex::x, &GpuVertex::u, c, &Corner::u, beside_x, s.whole, width != 1, right);
            const bool v_right = flat && flat_axis(v, &GpuVertex::y, &GpuVertex::v, c, &Corner::v, beside_y, s.whole, false, bottom);
            t.u0 += right.after < 0, t.u1 -= right.after > 0;
            if (!u_right)
                straighten(c, &Corner::u);
            if (!v_right)
                straighten(c, &Corner::v);
            if (right.cut || bottom.cut) {
                const auto rows = [&](const Few &part) {        // without the last row, and it
                    if (!bottom.cut)
                        return pieces(style, t, part);
                    pieces(style, t, side(part, &Corner::y, bottom.from, false));
                    Few row = side(part, &Corner::y, bottom.from, true);
                    for (Corner &k : row)
                        k.v = bottom.texel;
                    pieces(style, t, row);
                };
                colour(c, v);
                const Few all(c);
                if (!right.cut)
                    return rows(all);
                rows(side(all, &Corner::x, right.from, false));
                Few column = side(all, &Corner::x, right.from, true);
                for (Corner &k : column)
                    k.u = right.texel;
                return rows(column);
            }
        }
        pieces(style, t, c, v);
    }

    void rectangle(const Vertex &m, int x0, int y0, int x1, int y1, float u0 = 0, float v0 = 0, float u1 = 0, float v1 = 0)
    {
        Vertex made[4];
        for (int i = 0; i < 4; i++) {
            made[i] = m;
            made[i].uv[0] = i & 1 ? u1 : u0, made[i].uv[1] = i >> 1 ? v1 : v0;
        }
        Spot *to = lay(made, 4);
        for (int i = 0; i < 4; i++)
            to[i] = {{float((i & 1 ? x1 : x0) * scale), float((i >> 1 ? y1 : y0) * scale), 1, depth_now}};
    }

    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override
    {
        const Box box = {c.x, c.y, c.x + w, c.y + h};
        if (w <= 0 || h <= 0 || !box.meets(clip_of(s)))
            return;
        if (!s.textured && !s.semi && !s.check_mask && width == 1 && holds(clip_of(s), box)) {     // so the game begins a picture of a race
            const auto part = [&](uint8_t of255) { return full ? std::min(float(of255) / 8, 31.0f) : float(of255 >> 3); };
            if (begin_picture(box, part(c.r), part(c.g), part(c.b), s.set_mask))
                return;
        }
        Texture t;
        if (s.textured) {
            const bool wraps_u = c.u + w > 256, wraps_v = c.v + h > 256;
            t = want_texture(s, wraps_u ? 0 : c.u, wraps_v ? 0 : c.v, wraps_u ? 255 : c.u + w - 1, wraps_v ? 255 : c.v + h - 1);
        }
        t.how = sharp && s.sharp ? SHARP : 0;
        // the first and the last piece of a row or column may be cut
        const size_t most = s.textured ? size_t(w / t.u.size + 2) * size_t(h / t.v.size + 2) * 4 : 4;
        if (!begin(s, box, t.how, 0, false, false, false, most))
            return;
        Vertex m = model(s, t);
        paint(m, s, c.r, c.g, c.b);
        if (!s.textured)
            return rectangle(m, box.x0, box.y0, box.x1, box.y1);
        line_used[t.clut / 16] = submitted;
        for (int y = 0; y < h;) {
            const int v = c.v + y, tall = std::min(h - y, t.v.size - v % t.v.size), tv = t.v.start(v / t.v.size) + v % t.v.size;
            for (int x = 0; x < w;) {
                const int u = c.u + x, wide = std::min(w - x, t.u.size - u % t.u.size), tu = t.u.start(u / t.u.size) + u % t.u.size;
                m.bounds[0] = uint8_t(tu), m.bounds[1] = uint8_t(tv), m.bounds[2] = uint8_t(tu + wide - 1), m.bounds[3] = uint8_t(tv + tall - 1);
                if (texels) {
                    const float more = 1.0f / 256;      // what is right between two texels is the second, with any chip's rounding
                    rectangle(m, c.x + x, c.y + y, c.x + x + wide, c.y + y + tall, float(tu) + more, float(tv) + more, float(tu + wide) + more,
                              float(tv + tall) + more);
                }
                else
                    rectangle(m, c.x + x, c.y + y, c.x + x + wide, c.y + y + tall, (t.x + float(tu)) / t.w, (t.y + float(tv)) / t.h, (t.x + float(tu + wide)) / t.w,
                          (t.y + float(tv + tall)) / t.h);
                x += wide;
            }
            y += tall;
        }
    }

    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override
    {
        if (std::max(std::abs(b.x - a.x), std::abs(b.y - a.y)) >= VRAM_W)
            return;             // gpu.cpp drops these already
        GpuStyle style = s;
        style.textured = style.raw_texture = false;
        if (!begin(style, {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x) + 1, std::max(a.y, b.y) + 1}, 0, 0, false, false, false, size_t(VRAM_W) * 4))
            return;
        Vertex m = model(style, Texture());
        line_pixels(a, b, [&](int x, int y, uint8_t red, uint8_t green, uint8_t blue) {
            m.colour[0] = red, m.colour[1] = green, m.colour[2] = blue;
            rectangle(m, x, y, x + 1, y + 1);
        });
    }

    void squeeze(float w, float s) override { width = w, still = s, going = -1, before.holds = false; }

    // ---- areas ---------------------------------------------------------------------------
    // Into memory; but where the picture is the newer side it stays so, and has the new colour as well.
    void fill(int x, int y, int w, int h, uint16_t colour) override
    {
        if (w <= 0 || h <= 0)
            return;
        if (begin_picture({x, y, x + w, y + h}, float(colour & 31), float(colour >> 5 & 31), float(colour >> 10 & 31), colour >> 15))
            return;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            const Box b = {px, py, px + pw, py + ph};
            const uint64_t m = touched(b.x0, b.x1);
            Cells there;
            uint64_t beside = 0;        // cells that are only in vram
            for (int line = b.y0; line < b.y1; line++) {
                there.line[line] = drawn.line[line] & m;
                beside |= m & ~drawn.line[line];
            }
            // Where all of it is in the picture, as for the mirror, vram is old already and nobody looks there: then no texture has changed either.
            if (beside) {
                for (int line = b.y0; line < b.y1; line++) {
                    std::fill_n(&vram[size_t(line) * VRAM_W + px], pw, colour);
                    missing.line[line] |= m & ~drawn.line[line];
                }
                changed(b);
            }
            there.take(b, [&](const Box &cells) {
                const Box part = cells.cut(b);
                State want;
                want.set_mask = colour >> 15;
                start(want, part, GpuStyle(), false, false, FEW);
                Vertex v = {};
                v.colour[0] = uint8_t((colour & 31) << 3), v.colour[1] = uint8_t((colour >> 5 & 31) << 3), v.colour[2] = uint8_t((colour >> 10 & 31) << 3);
                rectangle(v, part.x0, part.y0, part.x1, part.y1);
            });
        });
    }

    void upload(int x, int y, int w, int h, const uint16_t *pixels) override
    {
        if (w <= 0 || h <= 0)
            return;
        std::vector<Box> partly;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            const Box b = {px, py, px + pw, py + ph};
            land_at(b);
            const uint64_t m = touched(b.x0, b.x1), full = whole(b.x0, b.x1);
            bool mixed = false;         // a cell of which only a part is new, and the rest is only in the picture
            for (int row = 0; row < ph; row++) {
                memcpy(&vram[size_t(py + row) * VRAM_W + px], pixels + size_t(oy + row) * w + ox, size_t(pw) * 2);
                uint64_t &d = drawn.line[py + row];
                d &= ~full;
                mixed = mixed || (d & m);
                missing.line[py + row] |= m & ~d;
            }
            changed(b);
            if (mixed)
                partly.push_back(b);
        });
        if (!partly.empty())
            put(partly);                // the cells that are missing stay so: there may be more in them
    }

    // What was drawn stays as fine as it is: through a texture that holds it. Else, and where that would not give the hardware's order, row by
    // row from the top, through memory.
    void copy(int from_x, int from_y, int x, int y, int w, int h) override
    {
        if (w <= 0 || h <= 0)
            return;
        from_x &= VRAM_W - 1, from_y &= VRAM_H - 1, x &= VRAM_W - 1, y &= VRAM_H - 1;
        const Box from = {from_x, from_y, from_x + w, from_y + h}, to = {x, y, x + w, y + h};
        const int down = (y - from_y) & (VRAM_H - 1);
        const bool inside = from.x1 <= VRAM_W && from.y1 <= VRAM_H && to.x1 <= VRAM_W && to.y1 <= VRAM_H, repeats = down > 0 && down < h;
        if (inside && !repeats && drawn.any(from) && have_held()) {
            land_at(from);
            land_at(to);
            want_picture(from);
            want_picture(to);
            submit();
            common();
            glBindFramebuffer(GL_FRAMEBUFFER, picture_fbo);
            bind(0, held);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, from.x0 * scale, from.y0 * scale, w * scale, h * scale);
            glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
            glUseProgram(copy_program);
            glUniform1f(copy_view, 0);
            quad(float(to.x0 * scale), float(to.y0 * scale), float(to.x1 * scale), float(to.y1 * scale), VRAM_W * scale, VRAM_H * scale, 0, 0, float(w * scale),
                 float(h * scale), float(VRAM_W * scale), float(VRAM_H * scale));
            draw_quads();
            draws_in(to);
            return;
        }
        std::vector<uint16_t> pixels(size_t(w) * h);
        read(from_x, from_y, w, h, pixels.data());
        for (int row = down; repeats && row < h; row++)         // what is read here was written by an earlier row
            for (int i = 0; i < w; i++) {
                const int column = (from_x + i - x) & (VRAM_W - 1);
                if (column < w)
                    pixels[size_t(row) * w + i] = pixels[size_t(row - down) * w + column];
            }
        upload(x, y, w, h, pixels.data());
    }

    bool have_held()
    {
        if (held || !g_snapshot_fits)
            return held;
        glActiveTexture(GL_TEXTURE0);
        held = target(VRAM_W * scale, VRAM_H * scale, GL_NEAREST);
        if (!gl_ok("making the texture for copies")) {
            glDeleteTextures(1, &held);
            held = 0;
        }
        return held;
    }

    void read(int x, int y, int w, int h, uint16_t *pixels) override
    {
        if (w <= 0 || h <= 0)
            return;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int ox, int oy) {
            want_memory({px, py, px + pw, py + ph});
            for (int row = 0; row < ph; row++)
                memcpy(pixels + size_t(oy + row) * w + ox, &vram[size_t(py + row) * VRAM_W + px], size_t(pw) * 2);
        });
    }

    void present(const GpuDisplay &d) override
    {
        last = d;
        const bool shown = d.enabled && d.w > 0 && d.h > 0 && window_w > 0 && window_h > 0;
        const Box from = Box{d.x, d.y, d.x + (d.rgb24 ? (d.w * 3 + 1) / 2 : d.w), d.y + d.h}.cut({0, 0, VRAM_W, VRAM_H});
        const int on = shown && !d.rgb24 ? stage_of(from) : -1;
        if (shown && !d.rgb24 && on < 0)
            want_picture(from);
        if (shown && d.rgb24)
            want_memory(from);
        submit();
        if (shown && !d.rgb24)
            see_screen(from);
        if (on >= 0)
            settle(stages[on]);
        shown_one();
        if (window_w <= 0 || window_h <= 0)
            return;
        common();
        const bool curves = shown && soft && (d.rgb24 || d.photo) && enlarged.fits(d.w, d.h, window_h);
        const auto corners = [&] {
            for (int corner : {0, 1, 2, 2, 1, 3})
                quads.insert(quads.end(), {float(corner & 1), float(corner >> 1), 0, 0});
            draw_quads();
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
            enlarged.enlarge(1, corners);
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
            float source[4] = {float(d.x * scale), float(d.y * scale), float(d.w * scale), float(d.h * scale)};
            float size[2] = {float(VRAM_W * scale), float(VRAM_H * scale)};
            if (curves) {
                bind(0, enlarged.large);
                source[0] = source[1] = 0, source[2] = size[0] = float(d.w * enlarged.times), source[3] = size[1] = float(d.h * enlarged.times);
            } else if (d.rgb24) {
                bind(0, movie);
                if (!movie)             // mostly `enlarged` has them
                    movie = texture(GL_RGBA, GL_UNSIGNED_BYTE, VRAM_W, VRAM_H, GL_LINEAR, GL_REPEAT);
                movie_picture(d);
                source[0] = source[1] = 0, source[2] = float(d.w), source[3] = float(d.h);
                size[0] = VRAM_W, size[1] = VRAM_H;
            } else if (on >= 0) {
                const Box &b = stages[on].area;
                bind(0, stages[on].texture);
                source[0] -= float(b.x0 * scale), source[1] -= float(b.y0 * scale);
                size[0] = float((b.x1 - b.x0) * scale), size[1] = float((b.y1 - b.y0) * scale);
            } else {
                bind(0, picture);
            }
            const Present &p = presents[presents[1].id && !source[0] && !source[1] && source[2] == size[0] && source[3] == size[1]];
            glUseProgram(p.id);
            const float sharp[2] = {std::max(float(w) / source[2], 1.0f), std::max(float(h) / source[3], 1.0f)};
            glUniform1f(p.gain, d.rgb24 ? 1 : 1 / (31 * unit()));
            glUniform4fv(p.source, 1, source);
            if (better.television) {
                glUniform2fv(p.size, 1, size);
                glUniform2fv(p.sharp, 1, sharp);
            } else {
                glUniform4f(p.sharp, sharp[0], sharp[1], 0.5f - 0.5f * sharp[0], 0.5f - 0.5f * sharp[1]);
                glUniform2f(p.last, source[2] - 1, source[3] - 1);
                glUniform4f(p.place, 1 / size[0], 1 / size[1], (source[0] + 0.5f) / size[0], (source[1] + 0.5f) / size[1]);
            }
            const float shift = better.television ? Television::SHIFT * float(h) / float(w) : 0;
            if (better.television) {
                float share[2];
                television.use(1, w, h, share, tiled);
                glUniform2fv(p.share, 1, share);
                glUniform1f(p.shift, precise ? shift : shift * source[2] / size[0]);
            }
            if (precise) {
                quad(0, 0, 1, 1, 1, 1, 0, 1, 1, 0, 1, 1);
            } else {
                // from the middle of the first pixel to that of the last: the filter must not take in what is beside the picture
                float at[2], span[2];
                const int out[2] = {w, h};
                for (int i = 0; i < 2; i++) {
                    span[i] = out[i] > 1 && float(out[i]) > source[2 + i] ? (source[2 + i] - 1) * float(out[i]) / float(out[i] - 1) : source[2 + i];
                    at[i] = source[i] + (source[2 + i] - span[i]) / 2;
                }
                at[0] += shift * source[2], span[0] -= 2 * shift * source[2];       // nor red and blue
                quad(0, 0, 1, 1, 1, 1, at[0], at[1] + span[1], at[0] + span[0], at[1], size[0], size[1]);
            }
            glViewport((window_w - w) / 2, (window_h - h) / 2, w, h);
            draw_quads();
        }
        plate.draw(window_w, window_h, corners);
        // once a picture is often enough: asking costs time
        gl_ok("in a picture");
        const double last = time.lap();
        gpu_gles_times.last += last, gpu_gles_times.waited = last - (gpu_gles_thread_ms() - worked);
    }
};

}   // namespace

GlesBackend *gpu_gles2_new() { return new Gl2Backend; }
