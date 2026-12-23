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
// Not done: the test of bit 15 before a pixel is drawn (GP0 E6h bit 1). The game never asks for it.
#include <GLES2/gl2.h>

#include <cstddef>
#include <cstring>
#include <string>

#include "gles_common.h"

namespace {

constexpr int INDEX_SIZE = 2048;        // lines 0-511 and 512-1023: the 4-bit view of VRAM, its left and right halves; 1024-1535: the 8-bit one
constexpr size_t MOST_VERTICES = 60000;

struct Vertex {
    float pos[3];               // in pixels of the picture, and w
    float uv[2];                // in the texture, 0 to 1; FINE and PLAIN: in texels, from `origin`
    uint8_t colour[4];          // the last one: how to look at the texture, How
    uint8_t style[4];           // 0 or 255: textured, semi-transparent; 255 for mode 0, 128 for mode 3; the haze
    uint8_t clut[4];            // where it begins in the texture of the CLUTs; FINE: after so many texels less one the texture begins again
    uint8_t bounds[4];          // FINE: the least u v, the greatest; nothing beside them is looked at
    uint16_t origin[2];         // FINE: where uv 0 0 is in the texture, in texels
};
static_assert(sizeof(Vertex) == 40, "the attributes are set up for this layout");

enum Source : uint8_t { FLAT, INDEXED, DIRECT };
enum How : uint8_t { SHARP = 32, SMOOTH = 64, HOLES = 128 };

struct State {
    Kind kind = OPAQUE;
    Source source = FLAT;
    bool dither = false, set_mask = false;
    Box clip = {0, 0, VRAM_W, VRAM_H};
    float width = 1, still = 0;         // squeeze()
    uint32_t haze = 0;                  // haze_of()
    bool hard = false;                  // something of it is smooth, sharp or has soft holes: it takes the FINE shader
};

struct Batch {
    State state;
    size_t first, count;
};

// ---- shaders -------------------------------------------------------------------

const char *const DRAW_ATTRIBUTES[] = {"a_pos", "a_uv", "a_colour", "a_style", "a_clut", "a_bounds", "a_origin", nullptr};
constexpr int DRAW_COUNT = 7;           // of them

// FULL is there for full colour, HAZE for that, and FINE for smooth textures, sharp instruments, textures with holes. Then the shader reckons
// with texels itself, which takes 32 bits: it asks for the four around a point, never for one that is not the polygon's own, and does the
// texture window. That is much work for each pixel, so a draw without any of it has a program of its own: the plain one or, with smooth edges,
// PLAIN, which is FINE for a single texel, but never one beside the polygon's own.
const char *const DRAW_VS = R"(
attribute vec3 a_pos;
attribute vec2 a_uv;
attribute vec4 a_colour;
attribute vec4 a_style;
attribute vec4 a_clut;
uniform vec2 u_size;
uniform vec2 u_squeeze;
uniform float u_dither_step;
varying vec2 v_uv;
varying vec2 v_clut;
varying vec3 v_colour;
varying vec4 v_style;
varying vec3 v_dither;
#ifdef FINE
attribute vec4 a_bounds;
attribute vec2 a_origin;
varying vec4 v_bounds;
varying vec4 v_window;      // the origin, and the size after which the texture begins again
varying float v_soft;
#endif
void main()
{
#ifdef FINE
    v_bounds = a_bounds;
    v_window = vec4(a_origin, a_clut.zw + 1.0);
    v_soft = a_colour.a;
#endif
    v_uv = a_uv;
    v_clut = (a_clut.xy + 0.5) / 256.0;
    v_colour = a_colour.rgb;
    v_style = a_style;
    v_dither = vec3(a_pos.xy * u_dither_step * a_pos.z, a_pos.z);      // it goes with the screen, not with the depth
    vec2 at = vec2(a_pos.x * u_squeeze.x + u_squeeze.y, a_pos.y);
    gl_Position = vec4((at / u_size * 2.0 - 1.0) * a_pos.z, 0.0, a_pos.z);
}
)";

// Fragment shaders get their precision and perhaps PRECISE, INDEXED or DIRECT, and DITHER before them.
const char *const DRAW_FS = R"(
uniform mediump sampler2D u_texture;
uniform mediump sampler2D u_cluts;
uniform mediump sampler2D u_dither;
uniform vec4 u_pass;        // whether to draw what is not semi-transparent, what is; the least alpha; whether alpha is bit 15
uniform float u_unit;       // a step of 31, in the picture
#ifdef HAZE
uniform vec3 u_haze;
#endif
varying STRAIGHT vec2 v_uv;
varying vec2 v_clut;
varying vec3 v_colour;
varying vec4 v_style;
varying STRAIGHT vec3 v_dither;
#ifdef FINE
varying vec4 v_bounds;
varying vec4 v_window;
varying float v_soft;
uniform vec2 u_texels;      // the size of the texture
uniform float u_scale;

vec4 texel_at(vec2 at)
{
    vec2 size = floor(v_window.zw + 0.5);
    vec2 i = clamp(at, floor(v_bounds.xy + 0.5), floor(v_bounds.zw + 0.5));
    i = floor(i - size * floor((i + 0.5) / size) + 0.5);
    vec2 uv = (floor(v_window.xy + 0.5) + i + 0.5) / u_texels;
#ifdef INDEXED
    float index = texture2D(u_texture, uv).r;
    vec4 texel = texture2D(u_cluts, vec2(index * 0.99609375 + v_clut.x, v_clut.y));
#else
    vec4 texel = texture2D(u_texture, uv);
#endif
    // The chip may give no more than 10 bits. These are the 31 steps, whole, as the PS1's arithmetic wants them.
    return vec4(floor(texel.rgb * 31.875 + 0.5) / 31.875, texel.a);
}

// Of what is drawn at all: the colour by its share, and the share
vec4 part(vec4 texel, float share)
{
    return vec4(texel.rgb, 1.0) * (share * step(0.25, texel.a));
}

vec4 near(vec2 i, float none)
{
    vec2 inside = step(floor(v_bounds.xy + 0.5), i) * step(i, floor(v_bounds.zw + 0.5));
    return texel_at(i) * (1.0 - none * (1.0 - inside.x * inside.y));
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
    if (holes > 0.5)
        rest.x = clamp((sum.a - 0.5) * steep + 0.5, 0.0, 1.0);
    if (holes > 0.5 ? rest.x <= 0.0 : sum.a < 0.5)
        return vec4(0.0);
    float sum15 = dot(step(vec4(0.75), vec4(a.a, b.a, c.a, d.a)), share);
    rest.y = step(sum.a, sum15 * 2.0);
    if (v_soft > 112.0 && v_soft < 160.0 && own.a > 0.25)       // holes only: elsewhere the texels are as they are
        return own;
    return vec4(sum.rgb / max(sum.a, 0.0001), 1.0);
}
#endif
#endif

void main()
{
#ifdef FULL
    vec3 value = clamp(v_colour, 0.0, 255.0);
#else
    vec3 value = floor(clamp(v_colour, 0.0, 255.0) + 0.5);
#endif
    float semi = v_style.y;
    float bit15 = 0.0;
    float drawn = 1.0;          // of the pixel
#if defined(INDEXED) || defined(DIRECT)
#if defined(PLAIN)
    vec4 texel = v_style.x < 0.5 ? vec4(1.0) : texel_at(floor(v_uv));
#elif defined(FINE)
    vec2 rest;
    vec4 texel = texel_here(rest);
    if (u_pass.w > 0.5) {       // without blending all of it or nothing
        texel.a *= step(0.5, rest.x);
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
    semi *= max(bit15, 1.0 - v_style.x);
#ifdef FULL
    value = mix(value, texel.rgb * value * 1.9921875, v_style.x);
#else
    // texel * colour / 16, whole: 3 more bits than VRAM has, so that dithering works on it
#if defined(FINE) && !defined(PLAIN)
    vec3 five = texel.rgb * 31.875;         // what is mixed is between two of the 31 steps
#else
    vec3 five = floor(texel.rgb * 31.875 + 0.5);
#endif
    value = mix(value, floor(five * value * 0.0625 + 0.03125), v_style.x);
#endif
#endif
    float mode0 = step(0.75, v_style.z);
    float mode3 = step(0.25, v_style.z) - mode0;
#ifdef HAZE
    // what is added or taken away gets less, it does not get the haze's colour
    value = mix(min(value, 255.0), u_haze * (1.0 - semi * (1.0 - mode0)), v_style.w);
#ifndef FULL
    value = floor(value + 0.5);
#endif
#endif
#ifdef DITHER
    value += floor(texture2DProj(u_dither, v_dither).r * 31.875 + 0.5) - 4.0;
#endif
#ifdef FULL
    vec3 colour = min(value * 0.125, 31.0);
#else
    vec3 colour = clamp(floor(value * 0.125 + 0.0625), 0.0, 31.0);
#endif
    if (mix(u_pass.x, u_pass.y, semi) < 0.5)
        discard;
    // B/2 + F/2: the factor of what is there, a half, goes out in alpha. B + F/4: F cut to 5 bits first, as the hardware does.
#ifdef FULL
    colour *= 1.0 - 0.75 * semi * mode3;
#else
    colour = mix(colour, floor(colour * 0.25 + 0.0625), semi * mode3);
#endif
    float factor = 1.0 - 0.5 * semi * mode0;
    // With blending on, alpha is that factor: 0 where the pixel replaces what is there.
    float alpha = mix(bit15 * u_pass.w, 1.0 - 0.5 * mode0, semi);
    alpha = 1.0 - (1.0 - alpha) * drawn;
    gl_FragColor = vec4(colour * u_unit * factor * drawn, max(alpha, u_pass.z));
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
// two is mixed. Elsewhere the chip's own bilinear filter.
const char *const PRESENT_FS = R"(
uniform mediump sampler2D u_texture;
uniform float u_gain;       // 31 is to be white
uniform vec4 u_source;      // x, y, w, h in the texture's pixels
uniform vec2 u_size;        // of the texture
uniform vec2 u_sharp;       // pixels of the window for one of the texture's
varying STRAIGHT vec2 v_uv;          // 0 to 1 over the picture, or, without the bits, the place in the texture
void main()
{
#ifdef PRECISE
    vec2 p = clamp(v_uv * u_source.zw, vec2(0.5), u_source.zw - 0.5) - 0.5;
    vec2 i = floor(p);
    vec2 f = clamp((p - i - 0.5) * u_sharp + 0.5, 0.0, 1.0);
    vec3 c = texture2D(u_texture, (u_source.xy + i + 0.5 + f) / u_size).rgb;
#else
    vec3 c = texture2D(u_texture, v_uv).rgb;
#endif
    gl_FragColor = vec4(min(c * u_gain, vec3(1.0)), 1.0);
}
)";

// The same as an old television. Every place in a texture comes from the vertices, for the chips without the bits.
const char *const TELEVISION_VS = R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
uniform vec2 u_share;       // of the waves' texture: the width and the height of the picture
uniform float u_shift;      // of red and blue, in v_uv
varying vec2 v_uv;
varying vec2 v_red;
varying vec2 v_blue;
varying vec2 v_line;
varying vec2 v_column;
void main()
{
    v_uv = a_uv;
    v_red = a_uv + vec2(u_shift, 0.0);
    v_blue = a_uv - vec2(u_shift, 0.0);
    v_line = vec2((0.5 - a_pos.y * 0.5) * u_share.y, 0.5);
    v_column = vec2((a_pos.x * 0.5 + 0.5) * u_share.x, 0.5);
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
varying STRAIGHT vec2 v_line;
varying STRAIGHT vec2 v_column;
#ifdef PRECISE
vec3 shown(vec2 place)
{
    vec2 p = clamp(place * u_source.zw, vec2(0.5), u_source.zw - 0.5) - 0.5;
    vec2 i = floor(p);
    vec2 f = clamp((p - i - 0.5) * u_sharp + 0.5, 0.0, 1.0);
    return texture2D(u_texture, (u_source.xy + i + 0.5 + f) / u_size).rgb;
}
#else
#define shown(place) texture2D(u_texture, place).rgb
#endif
void main()
{
    vec3 c = min(vec3(shown(v_red).r, shown(v_uv).g, shown(v_blue).b) * u_gain, vec3(1.0));
    float wave = texture2D(u_waves, v_line).r + texture2D(u_waves, v_column).g - 1.0;
    gl_FragColor = vec4(c + c * (1.0 - c) * wave * 2.0, 1.0);
}
)";

// ---- cells -----------------------------------------------------------------------
// The cells of a line are the bits of a number, the first the lowest.
uint64_t up_to(int cell) { return cell >= 64 ? ~0ull : (1ull << cell) - 1; }
uint64_t touched(int x0, int x1) { return up_to((x1 + 15) >> 4) & ~up_to(x0 >> 4); }       // of the pixels [x0, x1), at least one
uint64_t whole(int x0, int x1) { return up_to(x1 >> 4) & ~up_to((x0 + 15) >> 4); }

struct Cells {
    uint64_t line[VRAM_H] = {};

    bool any(const Box &b) const
    {
        const uint64_t m = touched(b.x0, b.x1);
        for (int y = b.y0; y < b.y1; y++)
            if (line[y] & m)
                return true;
        return false;
    }
    // Takes the cells that b touches out, as rectangles: f(Box)
    template <class F> void take(const Box &b, F f)
    {
        const uint64_t m = touched(b.x0, b.x1);
        for (int y = b.y0; y < b.y1;) {
            uint64_t bits = line[y] & m;
            int end = y;
            for (; end < b.y1 && (line[end] & m) == bits; end++)
                line[end] &= ~m;
            while (bits) {
                const int from = __builtin_ctzll(bits);
                const uint64_t after = ~(bits >> from);
                const int count = after ? __builtin_ctzll(after) : 64;
                f(Box{from * 16, y, std::min(from + count, 64) * 16, end});
                bits &= ~up_to(from + count);
            }
            y = end;
        }
    }
};

// ---- the backend -----------------------------------------------------------------

struct Gl2Backend : GlesBackend {
    std::vector<uint16_t> vram = std::vector<uint16_t>(size_t(VRAM_W) * VRAM_H);
    Cells drawn, missing;
    Cells old[3];                       // by GpuStyle::depth: the view of it, a texture, is older than vram
    uint32_t version[VRAM_H] = {};      // of a line of vram, for the CLUTs

    bool precise = false, narrow = false;       // the shaders have 32 bits; the picture has 5 5 5 1 bits
    bool full = false, soft = false, sharp = false, holes = false, fine = false;        // what of `better` is possible; FINE shaders
    GLuint smooth_fbo = 0;              // the picture again, for drawing with several samples a pixel; 0 without smooth edges
    GLuint picture = 0, picture_fbo = 0, small = 0, small_fbo = 0, held = 0, indices = 0, direct = 0, cluts = 0, dither = 0, movie = 0;
    GLuint buffers[4] = {};
    unsigned buffer_at = 0;

    struct Program {
        GLuint id = 0;
        GLint squeeze = -1, pass = -1, haze = -1;
    } programs[3][2][2];                // by Source, with dithering, and for a State that is hard
    GLuint copy_program = 0, present_program = 0;
    GLint copy_view = -1, out_gain = -1, out_source = -1, out_size = -1, out_sharp = -1, out_share = -1, out_shift = -1;

    std::vector<Vertex> vertices;
    std::vector<Batch> batches;         // the last one is open if is_open
    bool is_open = false;
    bool texels = false;                // the open one has its uv in texels: Vertex::uv
    std::vector<Box> boxes;             // of the primitives in an open SUB_TEXTURED batch: they must not overlap
    float width = 1, still = 0;
    float beside_x = 1.0f / 16, beside_y = 1.0f / 16;       // how far a triangle with whole coordinates is moved, left and up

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
        small = target(VRAM_W, VRAM_H, GL_NEAREST);
        small_fbo = gles_framebuffer(small);
        indices = texture(GL_LUMINANCE, GL_UNSIGNED_BYTE, INDEX_SIZE, INDEX_SIZE, GL_NEAREST, GL_REPEAT);
        direct = texture(GL_RGBA, GL_UNSIGNED_BYTE, VRAM_W, VRAM_H, GL_NEAREST, GL_REPEAT);
        cluts = texture(GL_RGBA, GL_UNSIGNED_BYTE, 256, 256, GL_NEAREST, GL_REPEAT);
        movie = texture(GL_RGBA, GL_UNSIGNED_BYTE, VRAM_W, VRAM_H, GL_LINEAR, GL_REPEAT);
        const int steps[16] = {-4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2};
        uint8_t table[16];
        for (int i = 0; i < 16; i++)
            table[i] = uint8_t((steps[i] + 4) * 8);
        dither = texture(GL_LUMINANCE, GL_UNSIGNED_BYTE, 4, 4, GL_NEAREST, GL_REPEAT, table);
        if (!picture_fbo || !small_fbo || !gl_ok("making the textures") || scale > g_highest_scale)
            return false;
        glGenBuffers(4, buffers);

        full = better.full_colour && !narrow;
        soft = better.soft_textures && precise;
        common();
        const Multisample several = better.soft_edges && precise ? Multisample::find() : Multisample();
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
        gpu_gles_is = {full, soft, smooth_fbo != 0};
        auto told = [](bool wanted, bool possible, const char *what) { return !wanted ? std::string() : std::string(possible ? ", " : ", not possible: ") + what; };
        port_log("gpu_gles2: scale %d%s%s%s%s", scale, told(better.full_colour, full, "full colour").c_str(), told(better.soft_textures, soft, "smooth textures").c_str(),
                 told(better.soft_edges, smooth_fbo, "smooth edges").c_str(), better.television ? ", as an old television" : "");

        const std::string better_head = std::string(full ? "#define FULL\n" : "") + (better.haze ? "#define HAZE\n" : "");
        const char *extensions = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        const std::string derivatives = holes && extensions && strstr(extensions, "GL_OES_standard_derivatives") ? "#extension GL_OES_standard_derivatives : enable\n#define DERIVATIVES\n" : "";
        std::string draw_fs = DRAW_FS;
        draw_fs.replace(draw_fs.find("SHARP_HERE"), strlen("SHARP_HERE"), SHARP_GLSL);
        const std::string head = std::string(precise ? "precision highp float;\n#define PRECISE\n" : "precision mediump float;\n") +
                                 (bits > 0 ? "#define STRAIGHT highp\n" : "#define STRAIGHT\n");       // from the vertices straight to a texture
        // With full colour the plain shader needs no more than 16 bits, and many chips do twice as much with those. The PS1's own rounding does.
        const std::string few = std::string("precision mediump float;\n") + (bits > 0 ? "#define STRAIGHT highp\n" : "#define STRAIGHT\n");
        for (int n = 0; n < 12; n++) {
            const int source = n / 4, dithered = n / 2 % 2, hard = n % 2;
            if (hard && (!fine || source == FLAT))
                continue;                   // submit() does not ask for it
            const std::string kind = source == INDEXED ? "#define INDEXED\n" : source == DIRECT ? "#define DIRECT\n" : "";
            const std::string look = better_head + (hard ? "#define FINE\n" : smooth_fbo ? "#define FINE\n#define PLAIN\n" : "");
            Program &p = programs[source][dithered][hard];
            p.id = gles_program((look + DRAW_VS).c_str(),
                                ((hard ? derivatives : "") + (hard || smooth_fbo || !full ? head : few) + look + kind +
                                                          (dithered && !full ? "#define DITHER\n" : "") + draw_fs).c_str(), "draw", DRAW_ATTRIBUTES);
            if (!p.id)
                return false;
            glUseProgram(p.id);
            p.squeeze = glGetUniformLocation(p.id, "u_squeeze");
            p.pass = glGetUniformLocation(p.id, "u_pass");
            p.haze = glGetUniformLocation(p.id, "u_haze");
            glUniform1f(glGetUniformLocation(p.id, "u_scale"), float(scale));
            glUniform2f(glGetUniformLocation(p.id, "u_size"), float(VRAM_W * scale), float(VRAM_H * scale));
            glUniform1f(glGetUniformLocation(p.id, "u_dither_step"), 1.0f / float(4 * scale));
            glUniform1f(glGetUniformLocation(p.id, "u_unit"), unit());
            if (source == DIRECT)
                glUniform2f(glGetUniformLocation(p.id, "u_texels"), VRAM_W, VRAM_H);
            else
                glUniform2f(glGetUniformLocation(p.id, "u_texels"), INDEX_SIZE, INDEX_SIZE);
            glUniform1i(glGetUniformLocation(p.id, "u_texture"), 0);
            glUniform1i(glGetUniformLocation(p.id, "u_cluts"), 1);
            glUniform1i(glGetUniformLocation(p.id, "u_dither"), 2);
        }
        copy_program = gles_program(QUAD_VS, (head + COPY_FS).c_str(), "copy", QUAD_ATTRIBUTES);
        present_program = gles_program(better.television ? TELEVISION_VS : QUAD_VS, (head + (better.television ? TELEVISION_FS : PRESENT_FS)).c_str(), "present", QUAD_ATTRIBUTES);
        if (!copy_program || !present_program)
            return false;
        glUseProgram(copy_program);
        copy_view = glGetUniformLocation(copy_program, "u_view");
        glUniform1f(glGetUniformLocation(copy_program, "u_unit"), unit());
        glUniform1i(glGetUniformLocation(copy_program, "u_texture"), 0);
        glUseProgram(present_program);
        out_gain = glGetUniformLocation(present_program, "u_gain");
        out_source = glGetUniformLocation(present_program, "u_source");
        out_size = glGetUniformLocation(present_program, "u_size");
        out_sharp = glGetUniformLocation(present_program, "u_sharp");
        out_share = glGetUniformLocation(present_program, "u_share");
        out_shift = glGetUniformLocation(present_program, "u_shift");
        glUniform1i(glGetUniformLocation(present_program, "u_texture"), 0);
        glUniform1i(glGetUniformLocation(present_program, "u_waves"), 1);

        // Everything black, on both sides.
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, picture_fbo);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        std::fill(vram.begin(), vram.end(), uint16_t(0));
        drawn = missing = Cells();
        for (Cells &c : old)
            memset(c.line, 0xFF, sizeof c.line);
        for (uint32_t &v : version)
            v++;
        forget_cluts();
        vertices.clear();
        batches.clear();
        is_open = false;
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
            for (auto &four : programs)
                for (auto &two : four)
                    for (Program &p : two)
                        glDeleteProgram(p.id);
            glDeleteProgram(copy_program);
            glDeleteProgram(present_program);
        }
        television.destroy(context_alive);
        picture = small = held = indices = direct = cluts = dither = movie = smooth_fbo = picture_fbo = small_fbo = 0;
        memset(buffers, 0, sizeof buffers);
        for (auto &four : programs)
            for (auto &two : four)
                for (Program &p : two)
                    p = Program();
        copy_program = present_program = 0;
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

    // Brings vram up to date in an area: the only thing that has the processor wait for the chip.
    void want_memory(const Box &b)
    {
        if (!drawn.any(b))
            return;
        gpu_gles_work.turns++;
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
        for (int y = b.y0; y < b.y1; y++) {
            for (Cells &c : old)
                c.line[y] |= m;
            version[y]++;
        }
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
    std::vector<uint8_t> bytes;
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
        if (is_open)
            batches.back().count = vertices.size() - batches.back().first;
        is_open = false;
        boxes.clear();
    }

    // Draws all that waits, in one go: one buffer, and the picture stays the target.
    void submit()
    {
        close();
        if (batches.empty())
            return;
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        bind(1, cluts);
        if (new_from < new_to)
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, new_from, 256, new_to - new_from, GL_RGBA, GL_UNSIGNED_BYTE, &clut_pixels[size_t(new_from) * 1024]);
        new_from = 256, new_to = 0;
        bind(2, dither);

        common();
        to_picture();
        glViewport(0, 0, VRAM_W * scale, VRAM_H * scale);
        glEnable(GL_SCISSOR_TEST);
        buffer(vertices.data(), vertices.size() * sizeof(Vertex));
        glVertexAttribPointer(DRAW_COUNT - 1, 2, GL_UNSIGNED_SHORT, GL_FALSE, sizeof(Vertex), reinterpret_cast<const void *>(offsetof(Vertex, origin)));
        attributes(fine ? DRAW_COUNT : DRAW_COUNT - 2, sizeof(Vertex), {{3, offsetof(Vertex, pos)}, {2, offsetof(Vertex, uv)}},
                   {{false, offsetof(Vertex, colour)}, {true, offsetof(Vertex, style)}, {false, offsetof(Vertex, clut)}, {false, offsetof(Vertex, bounds)}});
        for (const Batch &b : batches) {
            const State &s = b.state;
            const float left = s.still * float(scale) * (1 - s.width);
            const int x0 = int(lroundf(float(s.clip.x0 * scale) * s.width + left)), x1 = int(lroundf(float(s.clip.x1 * scale) * s.width + left));
            glScissor(x0, s.clip.y0 * scale, x1 - x0, (s.clip.y1 - s.clip.y0) * scale);
            const Program &p = programs[s.source][s.dither][s.hard];
            glUseProgram(p.id);
            glUniform2f(p.squeeze, s.width, left);
            if (p.haze >= 0)
                glUniform3f(p.haze, float(s.haze >> 16 & 255), float(s.haze >> 8 & 255), float(s.haze & 255));
            if (s.source != FLAT)
                bind(0, s.source == DIRECT ? direct : indices);
            draw_kind(s.kind, s.set_mask && s.kind != OPAQUE, [&](int pass, bool blended) {
                gpu_gles_work.batches++;
                glUniform4f(p.pass, pass != 2, pass != 1, pass == 3 || (s.set_mask && !blended), !blended);
                glDrawArrays(GL_TRIANGLES, GLint(b.first), GLsizei(b.count));
            });
        }
        glDisable(GL_SCISSOR_TEST);
        batches.clear();
        vertices.clear();
        submitted++;
    }

    // Makes ready for a primitive in this state that writes in `area`, which is not empty.
    void open(const State &want, const Box &area)
    {
        const uint64_t all = touched(area.x0, area.x1);
        want_picture(area);
        for (int y = area.y0; y < area.y1; y++)
            drawn.line[y] |= all;

        if (vertices.size() >= MOST_VERTICES)
            submit();
        bool fits = is_open;
        if (fits) {
            State &s = batches.back().state;
            fits = s.dither == want.dither && s.set_mask == want.set_mask && !memcmp(&s.clip, &want.clip, sizeof s.clip) && s.width == want.width && s.still == want.still &&
                   (s.source == want.source || s.source == FLAT || want.source == FLAT);
            if (want.kind == SUB_TEXTURED)
                for (const Box &b : boxes)
                    fits = fits && !b.meets(area);
            // What is plain may go along with what is hard: draws cost too. The other way round all of the open one would become hard.
            fits = fits && (s.hard || !want.hard || s.source == FLAT);
            fits = fits && join(s.kind, want.kind) && join_haze(s.haze, want.haze);
            if (fits)
                s.source = std::max(s.source, want.source), s.hard |= want.hard;
        }
        if (!fits) {
            close();
            batches.push_back({want, vertices.size(), 0});
            is_open = true;
        }
        if (want.kind == SUB_TEXTURED)
            boxes.push_back(area);
        texels = smooth_fbo || batches.back().state.hard;
    }

    // The same for one of the game's; false if it can write nothing.
    bool begin(const GpuStyle &s, Box area, uint8_t how, uint32_t haze = 0)
    {
        State want;
        want.hard = s.textured && how;
        want.haze = haze;
        want.clip = clip_of(s);
        area = area.cut(want.clip);
        if (area.empty())
            return false;
        want.width = width, want.still = still;
        if (width != 1) {               // from here on where it comes to
            area.x0 = std::max(int(floorf(still + (float(area.x0) - still) * width)), 0);
            area.x1 = std::min(int(ceilf(still + (float(area.x1) - still) * width)), VRAM_W);
            if (area.empty())
                return false;
        }
        if (s.check_mask) {
            static bool told = false;
            if (!told)
                port_log("gpu_gles2: bit 15 is not tested");
            told = true;
        }
        if (s.set_mask || s.check_mask)
            stop_merging("the mask");
        want.kind = kind_in_part(s, merge);
        want.source = !s.textured ? FLAT : s.depth == 2 ? DIRECT : INDEXED;
        want.dither = s.dither && !s.raw_texture;
        want.set_mask = s.set_mask;
        open(want, area);
        return true;
    }

    // ---- textures of a primitive -------------------------------------------------------
    // The texture window: along each axis the texel's number is as it is but for its upper bits.
    struct Axis {
        int size, mask, offset;         // the first is how far it goes till those bits change
        Axis(int m, int o) : size(m ? (m & -m) * 8 : 256), mask(m * 8), offset((o & m) * 8) {}
        int start(int part) const { return ((part * size) & 255 & ~mask) | offset; }        // the texel that the part's first one is
        bool one() const { return ((mask + size) & 255) == 0; }     // all parts have the same texels
    };

    struct Texture {
        Axis u = {0, 0}, v = {0, 0};
        float x = 0, y = 0, w = 1, h = 1;       // the page in its texture
        int clut = 0;
        int u0 = 0, v0 = 0, u1 = 255, v1 = 255; // what the primitive has of it, before the window
        uint8_t how = 0;
    };

    // The texels u0..u1 x v0..v1, inclusive, have to be there.
    Texture want_texture(const GpuStyle &s, int u0, int v0, int u1, int v1)
    {
        Texture t;
        t.u = Axis(s.window_mask_x, s.window_x);
        t.v = Axis(s.window_mask_y, s.window_y);
        t.u0 = u0, t.v0 = v0, t.u1 = u1, t.v1 = v1;
        if (t.u.mask)
            u0 = t.u.one() ? t.u.offset : 0, u1 = t.u.one() ? t.u.offset + t.u.size - 1 : 255;
        if (t.v.mask)
            v0 = t.v.one() ? t.v.offset : 0, v1 = t.v.one() ? t.v.offset + t.v.size - 1 : 255;
        const int shift = s.depth == 0 ? 2 : s.depth == 1 ? 1 : 0;
        auto each = [&](auto f) {
            wrapped(s.page_x + (u0 >> shift), s.page_y + v0, (u1 >> shift) - (u0 >> shift) + 1, v1 - v0 + 1,
                    [&](int px, int py, int pw, int ph, int, int) { f(Box{px, py, px + pw, py + ph}); });
        };
        each([&](const Box &b) {
            if (drawn.any(b)) {
                stop_merging("a texture that was drawn");      // from now on bit 15 of what is drawn counts
                want_memory(b);
            }
        });
        each([&](const Box &b) { view(s.depth, b); });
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

    // What of a polygon has its u or v on one side of a line
    static std::vector<Corner> side(const std::vector<Corner> &from, float Corner::*what, float at, bool above)
    {
        std::vector<Corner> to;
        for (size_t i = 0; i < from.size(); i++) {
            const Corner &a = from[i], &b = from[(i + 1) % from.size()];
            const float da = above ? a.*what - at : at - a.*what, db = above ? b.*what - at : at - b.*what;
            if (da >= 0)
                to.push_back(a);
            if ((da > 0 && db < 0) || (da < 0 && db > 0))
                to.push_back(between(a, b, what, at));
        }
        return to;
    }

    void corner(Vertex &m, const GpuStyle &s, const Texture &t, const Corner &c, float du, float dv)
    {
        m.pos[0] = c.x, m.pos[1] = c.y, m.pos[2] = c.w;
        if (texels)
            m.uv[0] = c.u + du, m.uv[1] = c.v + dv;
        else
            m.uv[0] = (t.x + c.u + du) / t.w, m.uv[1] = (t.y + c.v + dv) / t.h;
        paint(m, s, c.r, c.g, c.b);
        m.style[3] = uint8_t(c.haze + 0.5f);
        vertices.push_back(m);
    }

    // Any polygon, as triangles
    void pieces(const GpuStyle &s, const Texture &t, const std::vector<Corner> &all)
    {
        for (size_t i = 2; i < all.size(); i++) {
            const Corner c[3] = {all[0], all[i - 1], all[i]};
            pieces(s, t, c);
        }
    }

    // u and v of the corners are such that the texel at a point is the whole part of them there.
    void pieces(const GpuStyle &s, const Texture &t, const Corner c[3])
    {
        Vertex m = model(s, t);
        if (!s.textured) {
            for (int i = 0; i < 3; i++)
                corner(m, s, t, c[i], 0, 0);
            return;
        }
        line_used[t.clut / 16] = submitted;
        if (texels && t.u.one() && t.v.one()) {       // the shader does the window
            m.clut[2] = uint8_t(t.u.size - 1), m.clut[3] = uint8_t(t.v.size - 1);
            m.origin[0] = uint16_t(m.origin[0] + t.u.offset), m.origin[1] = uint16_t(m.origin[1] + t.v.offset);
            for (int i = 0; i < 3; i++)
                corner(m, s, t, c[i], 0, 0);
            return;
        }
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
        auto moved = [](const Axis &a, int part) { return float(a.start(part) - part * a.size); };
        auto bound = [&](int i, int j) {            // what of the primitive is in this part, where it is then
            const int du = int(moved(t.u, i)), dv = int(moved(t.v, j));
            m.bounds[0] = uint8_t(std::max(t.u0, i * t.u.size) + du), m.bounds[2] = uint8_t(std::min(t.u1, (i + 1) * t.u.size - 1) + du);
            m.bounds[1] = uint8_t(std::max(t.v0, j * t.v.size) + dv), m.bounds[3] = uint8_t(std::min(t.v1, (j + 1) * t.v.size - 1) + dv);
        };
        if (u0 == u1 && v0 == v1) {
            bound(u0, v0);
            for (int i = 0; i < 3; i++)
                corner(m, s, t, c[i], moved(t.u, u0), moved(t.v, v0));
            return;
        }
        const std::vector<Corner> whole = {c[0], c[1], c[2]};
        for (int i = u0; i <= u1; i++) {
            const std::vector<Corner> column = side(side(whole, &Corner::u, float(i * t.u.size), true), &Corner::u, float((i + 1) * t.u.size), false);
            for (int j = v0; j <= v1 && column.size() > 2; j++) {
                const std::vector<Corner> part = side(side(column, &Corner::v, float(j * t.v.size), true), &Corner::v, float((j + 1) * t.v.size), false);
                bound(i, j);
                for (size_t k = 2; k < part.size(); k++)
                    for (size_t n : {size_t(0), k - 1, k})
                        corner(m, s, t, part[n], moved(t.u, i), moved(t.v, j));
            }
        }
    }

    // u along x, or v along y, of a flat picture, see is_flat(). What is drawn texel for pixel has the texel of the PS1's pixel over all of it:
    // true, and u is right. What is stretched has over the PS1's last pixel the texel of that, and not the one after, which is something else in
    // VRAM: false, and where that pixel begins, and its u.
    struct Last {
        float from = 0, texel = 0;
    };
    bool flat_axis(const GpuVertex v[3], int16_t GpuVertex::*place, uint8_t GpuVertex::*texel, Corner c[3], float Corner::*what, float beside, Last &last) const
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

    void triangle(const GpuStyle &s, const GpuVertex v[3]) override
    {
        const bool exact = v[0].exact.z > 0;
        Box box;
        if (exact) {
            const Exact &a = v[0].exact, &b = v[1].exact, &c = v[2].exact;
            box = {int(floorf(std::min({a.x, b.x, c.x}))), int(floorf(std::min({a.y, b.y, c.y}))), int(ceilf(std::max({a.x, b.x, c.x}))) + 1,
                   int(ceilf(std::max({a.y, b.y, c.y}))) + 1};
        } else {
            if ((v[1].x - v[0].x) * (v[2].y - v[0].y) == (v[1].y - v[0].y) * (v[2].x - v[0].x))
                return;
            box = {std::min({v[0].x, v[1].x, v[2].x}), std::min({v[0].y, v[1].y, v[2].y}), std::max({v[0].x, v[1].x, v[2].x}) + 1, std::max({v[0].y, v[1].y, v[2].y}) + 1};
            if (box.x1 - box.x0 > VRAM_W || box.y1 - box.y0 > VRAM_H)
                return;         // the hardware draws nothing of these
        }
        if (!box.meets(clip_of(s)))
            return;
        Texture t;
        const GpuTexels shown(v);
        if (s.textured)
            t = want_texture(s, shown.u0, shown.v0, shown.u1, shown.v1);
        if (sharp && s.sharp) {         // of what is drawn texel for pixel the last one is not the picture's
            const auto backwards = [&](int16_t GpuVertex::*place, uint8_t GpuVertex::*texel) {
                const GpuVertex &a = v[0], &b = v[1].*place != a.*place ? v[1] : v[2];
                return (b.*place > a.*place) != (b.*texel > a.*texel);
            };
            (backwards(&GpuVertex::x, &GpuVertex::u) ? t.u0 : t.u1) += backwards(&GpuVertex::x, &GpuVertex::u) ? 1 : -1;
            (backwards(&GpuVertex::y, &GpuVertex::v) ? t.v0 : t.v1) += backwards(&GpuVertex::y, &GpuVertex::v) ? 1 : -1;
        }
        t.how = uint8_t(exact ? (soft ? SMOOTH : 0) | (holes && s.holes ? HOLES : 0) : sharp && s.sharp ? SHARP : 0);
        if (!begin(s, box, t.how, better.haze ? haze_of(s, v) : 0))
            return;
        Corner c[3];
        for (int i = 0; i < 3; i++) {
            c[i] = {0, 0, 1, v[i].fine_u() + 0.5f, v[i].fine_v() + 0.5f, float(v[i].r), float(v[i].g), float(v[i].b), float(v[i].haze)};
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
            const bool u_right = flat && flat_axis(v, &GpuVertex::x, &GpuVertex::u, c, &Corner::u, beside_x, right);
            const bool v_right = flat && flat_axis(v, &GpuVertex::y, &GpuVertex::v, c, &Corner::v, beside_y, bottom);
            if (!u_right)
                straighten(c, &Corner::u);
            if (!v_right)
                straighten(c, &Corner::v);
            if (flat && scale > 1 && !(u_right && v_right)) {
                std::vector<Corner> parts[2] = {{c[0], c[1], c[2]}, {}};       // without the last column, and it
                if (!u_right) {
                    parts[1] = side(parts[0], &Corner::x, right.from, true);
                    parts[0] = side(parts[0], &Corner::x, right.from, false);
                    for (Corner &k : parts[1])
                        k.u = right.texel;
                }
                for (const std::vector<Corner> &part : parts) {
                    if (v_right) {
                        pieces(s, t, part);
                        continue;
                    }
                    pieces(s, t, side(part, &Corner::y, bottom.from, false));
                    std::vector<Corner> row = side(part, &Corner::y, bottom.from, true);
                    for (Corner &k : row)
                        k.v = bottom.texel;
                    pieces(s, t, row);
                }
                return;
            }
        }
        pieces(s, t, c);
    }

    void rectangle(const Vertex &m, int x0, int y0, int x1, int y1, float u0 = 0, float v0 = 0, float u1 = 0, float v1 = 0)
    {
        for (int i : {0, 1, 2, 2, 1, 3}) {
            vertices.push_back(m);
            Vertex &o = vertices.back();
            o.pos[0] = float((i & 1 ? x1 : x0) * scale), o.pos[1] = float((i >> 1 ? y1 : y0) * scale), o.pos[2] = 1;
            o.uv[0] = i & 1 ? u1 : u0, o.uv[1] = i >> 1 ? v1 : v0;
        }
    }

    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override
    {
        const Box box = {c.x, c.y, c.x + w, c.y + h};
        if (w <= 0 || h <= 0 || !box.meets(clip_of(s)))
            return;
        Texture t;
        if (s.textured) {
            const bool wraps_u = c.u + w > 256, wraps_v = c.v + h > 256;
            t = want_texture(s, wraps_u ? 0 : c.u, wraps_v ? 0 : c.v, wraps_u ? 255 : c.u + w - 1, wraps_v ? 255 : c.v + h - 1);
        }
        t.how = sharp && s.sharp ? SHARP : 0;
        if (!begin(s, box, t.how))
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
        if (!begin(style, {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x) + 1, std::max(a.y, b.y) + 1}, 0))
            return;
        Vertex m = model(style, Texture());
        line_pixels(a, b, [&](int x, int y, uint8_t red, uint8_t green, uint8_t blue) {
            m.colour[0] = red, m.colour[1] = green, m.colour[2] = blue;
            rectangle(m, x, y, x + 1, y + 1);
        });
    }

    void squeeze(float w, float s) override { width = w, still = s; }

    // ---- areas ---------------------------------------------------------------------------
    // Into memory; but where the picture is the newer side it stays so, and has the new colour as well.
    void fill(int x, int y, int w, int h, uint16_t colour) override
    {
        if (w <= 0 || h <= 0)
            return;
        wrapped(x, y, w, h, [&](int px, int py, int pw, int ph, int, int) {
            const Box b = {px, py, px + pw, py + ph};
            const uint64_t m = touched(b.x0, b.x1);
            Cells there;
            for (int line = b.y0; line < b.y1; line++) {
                std::fill_n(&vram[size_t(line) * VRAM_W + px], pw, colour);
                there.line[line] = drawn.line[line] & m;
                missing.line[line] |= m & ~drawn.line[line];
            }
            changed(b);
            there.take(b, [&](const Box &cells) {
                const Box part = cells.cut(b);
                State want;
                want.set_mask = colour >> 15;
                open(want, part);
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
            for (int line = to.y0; line < to.y1; line++)
                drawn.line[line] |= touched(to.x0, to.x1);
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
        if (shown && !d.rgb24)
            want_picture(from);
        if (shown && d.rgb24)
            want_memory(from);
        submit();
        if (window_w <= 0 || window_h <= 0)
            return;
        common();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, window_w, window_h);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (shown) {
            int w = 0, h = 0;
            place(d, w, h);
            float source[4] = {float(d.x * scale), float(d.y * scale), float(d.w * scale), float(d.h * scale)};
            float size[2] = {float(VRAM_W * scale), float(VRAM_H * scale)};
            glUseProgram(present_program);
            if (d.rgb24) {
                bind(0, movie);
                movie_picture(d);
                source[0] = source[1] = 0, source[2] = float(d.w), source[3] = float(d.h);
                size[0] = VRAM_W, size[1] = VRAM_H;
            } else {
                bind(0, picture);
            }
            glUniform1f(out_gain, d.rgb24 ? 1 : 1 / (31 * unit()));
            glUniform4fv(out_source, 1, source);
            glUniform2fv(out_size, 1, size);
            glUniform2f(out_sharp, std::max(float(w) / source[2], 1.0f), std::max(float(h) / source[3], 1.0f));
            const float shift = better.television ? Television::SHIFT * float(h) / float(w) : 0;
            if (better.television) {
                float share[2];
                television.use(1, w, h, share);
                glUniform2fv(out_share, 1, share);
                glUniform1f(out_shift, precise ? shift : shift * source[2] / size[0]);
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
        // once a picture is often enough: asking costs time
        gl_ok("in a picture");
    }

    // A picture of a movie, 3 bytes a pixel, into the bound texture
    void movie_picture(const GpuDisplay &d)
    {
        const int w = std::min(d.w, VRAM_W), h = std::min(d.h, VRAM_H);
        bytes.resize(size_t(w) * h * 4);
        uint8_t *to = bytes.data();
        for (int y = 0; y < h; y++) {
            const uint16_t *line = &vram[size_t((d.y + y) & (VRAM_H - 1)) * VRAM_W];
            auto byte = [&](int n) { return uint8_t(line[(d.x + n / 2) & (VRAM_W - 1)] >> (n % 2 * 8)); };
            for (int x = 0; x < w; x++, to += 4)
                to[0] = byte(x * 3), to[1] = byte(x * 3 + 1), to[2] = byte(x * 3 + 2), to[3] = 255;
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
    }
};

}   // namespace

GlesBackend *gpu_gles2_new() { return new Gl2Backend; }
