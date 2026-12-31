// What the two GLES backends (gpu_gles.cpp, gpu_gles2.cpp) share. Include a GL header before it.
#pragma once
#include <EGL/egl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "fps.h"
#include "gpu_gles.h"
#include "port.h"

constexpr int VRAM_W = 1024, VRAM_H = 512;
// 1440 lines of the game's 240. The picture is 1024 x 512 times this, 4 bytes a pixel: 75 MB at 6.
constexpr int MAX_SCALE = 6;

// How a batch is blended.
enum Kind : uint8_t {
    OPAQUE,                     // no blending, the shader's alpha is bit 15
    ADD_TEXTURED,               // modes 0, 1, 3: colour = F + B * alpha; the alpha kept is the factor, not 0 exactly where bit 15 is set
    ADD_FLAT,                   // the same untextured, where the alpha kept is 0 (bit 15 clear)
    SUB_TEXTURED,               // mode 2: first the opaque texels, then the others are subtracted
    SUB_FLAT
};

inline Kind kind_of(bool textured, bool semi, int mode)
{
    if (!semi)
        return OPAQUE;
    if (mode == 2)
        return textured ? SUB_TEXTURED : SUB_FLAT;
    return textured ? ADD_TEXTURED : ADD_FLAT;
}

// What of a style may have pixels that are drawn in part: only blending can do that, and it spoils bit 15.
inline Kind kind_in_part(const GpuStyle &s, bool merge)
{
    const Kind kind = kind_of(s.textured, s.semi, s.blend);
    return kind == OPAQUE && merge && (s.sharp || s.holes) ? ADD_TEXTURED : kind;
}

// The haze of a batch: its colour, and bit 24 if there is any.
inline uint32_t haze_of(const GpuStyle &s, const GpuVertex *v, int count = 3)
{
    return v[0].haze | v[1].haze | v[2].haze | v[count - 1].haze ? 1u << 24 | uint32_t(s.haze[0]) << 16 | uint32_t(s.haze[1]) << 8 | s.haze[2] : 0;
}

// Two batches may be one if one of them has none, or both the same.
inline bool join_haze(uint32_t &open, uint32_t next)
{
    if (open && next && open != next)
        return false;
    open |= next;
    return true;
}

// The passes a batch takes: draw(pass, whether it is blended). Pass 0 is everything, 1 only what is not semi-transparent, 2 only what is,
// 3 only bit 15. Blending is off before and after.
template <class F> void draw_kind(Kind kind, bool mask_pass, F draw)
{
    // the source's colour is taken whole (ONE), what is there times the source's alpha
    auto blend = [](GLenum equation, GLenum destination, GLenum alpha_source) {
        glEnable(GL_BLEND);
        glBlendEquationSeparate(equation, GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, destination, alpha_source, GL_ZERO);
    };
    switch (kind) {
    case OPAQUE:
        draw(0, false);
        break;
    case ADD_TEXTURED:
        blend(GL_FUNC_ADD, GL_SRC_ALPHA, GL_ONE);
        draw(0, true);
        break;
    case ADD_FLAT:
        blend(GL_FUNC_ADD, GL_SRC_ALPHA, GL_ZERO);
        draw(0, true);
        break;
    case SUB_TEXTURED:
        draw(1, false);
        blend(GL_FUNC_REVERSE_SUBTRACT, GL_ONE, GL_ONE);
        draw(2, true);
        break;
    case SUB_FLAT:
        blend(GL_FUNC_REVERSE_SUBTRACT, GL_ONE, GL_ZERO);
        draw(0, true);
        break;
    }
    if (kind != OPAQUE)
        glDisable(GL_BLEND);
    if (mask_pass) {
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
        draw(3, false);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
}

// ---- instruments -------------------------------------------------------------------------
// The second level of the xBR filter (Hyllian, 2011): it looks at the 21 texels around a place for edges that go aslant in steps, and draws
// them straight. For both backends' shaders. They have before it: TEXEL near(vec2 i, float none), texel i of the sprite; beside the sprite nothing if
// `none` is 1, else what is at its edge. And vec4 even(TEXEL), its colour, its alpha 0 where nothing is drawn, a half, or 1 with bit 15.
// A Mali has room for 64 numbers a pixel. What is more it puts into memory and fetches again, and that cost more than all the rest. So a texel is
// kept as what takes the least room, and the order is one in which few numbers wait for others.
constexpr const char *SHARP_GLSL = R"(
float light(TEXEL texel)
{
    vec4 c = even(texel);
    return c.a < 0.25 ? 408.0 : dot(c.rgb, vec3(76.245, 149.685, 29.07));     // what is not drawn is a colour of its own
}

// Of four texels around i, each one number before the next is looked at
vec4 lights(vec2 i, vec4 x, vec4 y, float none)
{
    return vec4(light(near(i + vec2(x.x, y.x), none)), light(near(i + vec2(x.y, y.y), none)), light(near(i + vec2(x.z, y.z), none)), light(near(i + vec2(x.w, y.w), none)));
}

vec4 differ(vec4 a, vec4 b)
{
    return vec4(notEqual(a, b));
}

vec4 alike(vec4 a, vec4 b)
{
    return 1.0 - step(15.0, abs(a - b));
}

vec4 unlike(vec4 f, vec4 a, vec4 b)
{
    return (1.0 - alike(f, a)) * (1.0 - alike(f, b));
}

vec4 apart(vec4 a, vec4 b, vec4 c, vec4 d, vec4 e, vec4 f, vec4 g, vec4 h)
{
    return abs(a - b) + abs(a - c) + abs(d - e) + abs(d - f) + 4.0 * abs(g - h);
}

// at: in texels; size: pixels for one of them. The colour where anything is drawn; rest: how much of the pixel that is, and how much of it has bit 15
vec4 sharp_texel(vec2 at, float size, out vec2 rest)
{
    vec2 i = floor(at);
    vec2 p = at - i;
    TEXEL E = near(i, 0.0);
    float none = 1.0 - step(0.25, even(E).a);
    TEXEL B = near(i + vec2(0.0, -1.0), none);
    TEXEL D = near(i + vec2(-1.0, 0.0), none);
    TEXEL F = near(i + vec2(1.0, 0.0), none);
    TEXEL H = near(i + vec2(0.0, 1.0), none);
    vec4 e = vec4(light(E));
    vec4 b = vec4(light(B), light(D), light(H), light(F));
    TEXEL q = E;
    float w = 0.0;
    vec4 corner = differ(e, b.wxyz) * differ(e, b.zwxy);
    if (dot(corner, vec4(1.0)) > 0.0) {
        vec4 i5 = lights(i, vec4(1.0, 2.0, -1.0, -2.0), vec4(2.0, -1.0, -2.0, 1.0), none);
        vec4 i4 = lights(i, vec4(2.0, 1.0, -2.0, -1.0), vec4(1.0, -2.0, -1.0, 2.0), none);
        vec4 h5 = lights(i, vec4(0.0, 2.0, 0.0, -2.0), vec4(2.0, 0.0, -2.0, 0.0), none);
        vec4 c = lights(i, vec4(1.0, -1.0, -1.0, 1.0), vec4(-1.0, -1.0, 1.0, 1.0), none);
        vec4 d = b.yzwx;
        vec4 f = b.wxyz;
        vec4 g = c.zwxy;
        vec4 h = b.zwxy;
        vec4 k = c.wxyz;
        vec4 f4 = h5.yzwx;
        vec4 along = apart(e, c, g, k, h5, f4, h, f);
        vec4 some = alike(e, k) * max(unlike(f, f4, i4), unlike(h, h5, i5));
        vec4 edge = corner * vec4(lessThan(along, apart(h, d, i5, f, i4, b, e, k)));
        edge *= max(some, max(max(unlike(f, b, c), unlike(h, d, g)), max(alike(e, g), alike(e, c))));
        vec4 flatter = step(2.0 * abs(f - g), abs(h - c)) * differ(e, g) * differ(d, g);
        vec4 steeper = step(2.0 * abs(h - c), abs(f - g)) * differ(e, c) * differ(b, c);
        vec4 y = vec4(1.0, -1.0, -1.0, 1.0) * p.y;
        vec4 m = clamp((y + vec4(1.0, 1.0, -1.0, -1.0) * p.x - vec4(1.5, 0.5, -0.5, 0.5)) * size / 1.42 + 0.5, 0.0, 1.0);
        m = max(m, flatter * clamp((y + vec4(0.5, 2.0, -0.5, -2.0) * p.x - vec4(1.0, 1.0, -0.5, 0.0)) * size / 1.2 + 0.5, 0.0, 1.0));
        m = max(m, steeper * clamp((y + vec4(2.0, 0.5, -2.0, -0.5) * p.x - vec4(2.0, 0.0, -1.0, 0.5)) * size / 2.24 + 0.5, 0.0, 1.0));
        m *= edge;
        vec4 nearer = step(abs(e - f), abs(e - h));
        w = m.x;
        q = nearer.x > 0.5 ? F : H;
        if (m.y > w) {
            w = m.y;
            q = nearer.y > 0.5 ? B : F;
        }
        if (m.z > w) {
            w = m.z;
            q = nearer.z > 0.5 ? D : B;
        }
        if (m.w > w) {
            w = m.w;
            q = nearer.w > 0.5 ? H : D;
        }
    }
    vec4 own = even(E);
    vec4 other = even(q);
    vec4 sum = vec4(own.rgb, 1.0) * ((1.0 - none) * (1.0 - w)) + vec4(other.rgb, 1.0) * (step(0.25, other.a) * w);
    float of15 = step(0.75, own.a) * (1.0 - w) + step(0.75, other.a) * w;
    float all = max(sum.a, 0.0001);
    rest = vec2(sum.a, of15 / all);
    return vec4(sum.rgb / all, 1.0);
}
)";

// ---- as an old television -----------------------------------------------------------------
// Dark lines, hardly visible columns, and red and blue a little to the left and the right of green. A line is a whole number of the window's
// pixels: else some come out thicker than others. How dark they are is measured on a picture the filter was made after: most in the shadows,
// less the brighter it is, c + c * (1 - c) * wave, so that the picture is as bright as without them and white stays white.
// The waves come from a texture and not from the pixel's place: chips with 16 bits in a fragment shader cannot count so far.
struct Television {
    static constexpr float SHIFT = 0.003f;      // of red and blue, in heights of the picture
    GLuint waves = 0;                           // a pixel for each of the window: red the lines from the top, green the columns
    int w = 0, h = 0, n = 0;
    float tiles[2] = {};

    // Whether the chip can lay a texture of any size side by side with itself. Then one look at it gives both waves.
    static bool can_tile()
    {
        const char *all = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS)), *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        return (all && strstr(all, "GL_OES_texture_npot")) || (version && strstr(version, "OpenGL ES 3"));
    }

    // Binds the waves for a picture of this size to the unit. share: how much of the texture its width and its height are. tiled: the texture is
    // one period of each wave, and the picture's width and height are many of it.
    void use(int unit, int new_w, int new_h, float share[2], bool tiled)
    {
        glActiveTexture(GLenum(GL_TEXTURE0 + unit));
        if (!waves)
            glGenTextures(1, &waves);
        glBindTexture(GL_TEXTURE_2D, waves);
        if (new_w != w || new_h != h) {
            w = new_w, h = new_h;
            GLint largest = 0;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largest);
            n = std::min(std::max(w, h), int(largest));
            const long line = std::max(lroundf(float(h) / 204), 2l), column = std::max(lroundf(float(h) / 284), 2l);
            auto wave = [](long i, long period, float depth) {
                return uint8_t(lroundf(127.5f + 127.5f * depth * cosf(6.2831853f * float(i % period) / float(period))));
            };
            const int across = tiled ? int(column) : n, down = tiled ? int(line) : 1;
            std::vector<uint8_t> all(size_t(across) * down * 4, 255);
            for (int i = 0; i < across * down; i++) {
                const int x = i % across, y = tiled ? i / across : x;
                all[size_t(i) * 4] = wave(y, line, 0.55f), all[size_t(i) * 4 + 1] = wave(x, column, 0.08f);
            }
            tiles[0] = float(w) / float(column), tiles[1] = float(h) / float(line);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, across, down, 0, GL_RGBA, GL_UNSIGNED_BYTE, all.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, tiled ? GL_REPEAT : GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, tiled ? GL_REPEAT : GL_CLAMP_TO_EDGE);
        }
        share[0] = tiled ? tiles[0] : float(w) / float(n), share[1] = tiled ? tiles[1] : float(h) / float(n);
    }

    void destroy(bool context_alive)
    {
        if (context_alive)
            glDeleteTextures(1, &waves);
        *this = Television();
    }
};

// ---- movies and photos -------------------------------------------------------------------
inline GLuint gles_program(const char *vs, const char *fs, const char *name, const char *const *attributes = nullptr);
inline GLuint gles_framebuffer(GLuint t);

// A picture that has no more than the PS1's pixels, several times as large and smooth: by Catmull and Rom's curves, which leave it sharper than the
// chip's own filter does. It goes into a texture, and that to the window as any other picture. Shaders of GLES 2, which a context of GLES 3 has too.
struct Enlarged {
    static constexpr const char *VS = R"(
attribute vec2 a_corner;    // 0 to 1
uniform vec4 u_part;        // of the texture: where it begins, and how large it is
varying highp vec2 v_at;
void main()
{
    v_at = u_part.xy + a_corner * u_part.zw;
    gl_Position = vec4(a_corner * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static constexpr const char *COPY_FS = R"(
precision mediump float;
uniform sampler2D u_texture;
varying highp vec2 v_at;
void main()
{
    gl_FragColor = vec4(texture2D(u_texture, v_at).rgb, 1.0);
}
)";
    // 16 texels with 9 looks: the two in the middle of a line are one, at the place between them that gives their shares
    static constexpr const char *CURVES_FS = R"(
precision highp float;
uniform mediump sampler2D u_texture;
uniform vec2 u_size;
uniform float u_gain;
varying highp vec2 v_at;
void main()
{
    vec2 p = v_at * u_size;
    vec2 c = floor(p - 0.5) + 0.5;
    vec2 f = p - c;
    vec2 w0 = f * (f * (1.0 - 0.5 * f) - 0.5);
    vec2 w1 = 1.0 + f * f * (1.5 * f - 2.5);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (0.5 * f - 0.5);
    vec2 w = w1 + w2;
    vec2 a = (c - 1.0) / u_size;
    vec2 b = (c + w2 / w) / u_size;
    vec2 d = (c + 2.0) / u_size;
    vec3 sum = (texture2D(u_texture, a).rgb * w0.x + texture2D(u_texture, vec2(b.x, a.y)).rgb * w.x + texture2D(u_texture, vec2(d.x, a.y)).rgb * w3.x) * w0.y;
    sum += (texture2D(u_texture, vec2(a.x, b.y)).rgb * w0.x + texture2D(u_texture, b).rgb * w.x + texture2D(u_texture, vec2(d.x, b.y)).rgb * w3.x) * w.y;
    sum += (texture2D(u_texture, vec2(a.x, d.y)).rgb * w0.x + texture2D(u_texture, vec2(b.x, d.y)).rgb * w.x + texture2D(u_texture, d).rgb * w3.x) * w3.y;
    gl_FragColor = vec4(clamp(sum * u_gain, 0.0, 1.0), 1.0);
}
)";

    GLuint small = 0, small_fbo = 0, large = 0, large_fbo = 0, copy = 0, curves = 0;
    int w = 0, h = 0, times = 0;
    bool fails = false;

    // Has the textures for a picture of this size and a window so high. false: it cannot be done.
    bool fits(int new_w, int new_h, int window_h)
    {
        GLint largest = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largest);
        const int wanted = std::min({std::max((window_h + new_h - 1) / new_h, 1), MAX_SCALE, int(largest) / std::max(new_w, new_h)});
        if (fails || wanted < 1)
            return false;
        if (new_w == w && new_h == h && wanted == times)
            return true;
        if (!copy) {
            const char *const names[] = {"a_corner", nullptr};
            copy = gles_program(VS, COPY_FS, "copy a photo", names), curves = gles_program(VS, CURVES_FS, "enlarge", names);
        }
        forget_pictures();
        w = new_w, h = new_h, times = wanted;
        const auto make = [](int across, int down) {
            GLuint t = 0;
            glActiveTexture(GL_TEXTURE0);
            glGenTextures(1, &t);
            glBindTexture(GL_TEXTURE_2D, t);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, across, down, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            return t;
        };
        small = make(w, h), large = make(w * times, h * times);
        small_fbo = gles_framebuffer(small), large_fbo = gles_framebuffer(large);
        fails = !copy || !curves || !small_fbo || !large_fbo;
        if (fails)
            port_log("gpu_gles: movies and photos are not smoothed");
        return !fails;
    }

    // A part of a texture into the small one; corners() draws a quad of 0 to 1 with attribute 0
    template <class F> void take(GLuint from, const float part[4], F corners)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, small_fbo);
        glViewport(0, 0, w, h);
        glUseProgram(copy);
        run(copy, from, part, corners);
    }

    // The small one into the large one
    template <class F> void enlarge(float gain, F corners)
    {
        const float whole[4] = {0, 0, 1, 1};
        glBindFramebuffer(GL_FRAMEBUFFER, large_fbo);
        glViewport(0, 0, w * times, h * times);
        glUseProgram(curves);
        glUniform2f(glGetUniformLocation(curves, "u_size"), float(w), float(h));
        glUniform1f(glGetUniformLocation(curves, "u_gain"), gain);
        run(curves, small, whole, corners);
    }

    template <class F> static void run(GLuint program, GLuint from, const float part[4], F corners)
    {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, from);
        glUniform1i(glGetUniformLocation(program, "u_texture"), 0);
        glUniform4fv(glGetUniformLocation(program, "u_part"), 1, part);
        corners();
    }

    void forget_pictures()
    {
        const GLuint fbos[2] = {small_fbo, large_fbo}, textures[2] = {small, large};
        glDeleteFramebuffers(2, fbos);
        glDeleteTextures(2, textures);
        small = small_fbo = large = large_fbo = 0;
        w = h = times = 0;
    }

    void destroy(bool context_alive)
    {
        if (context_alive) {
            forget_pictures();
            glDeleteProgram(copy);
            glDeleteProgram(curves);
        }
        *this = Enlarged();
    }
};

// The number of fps.h over the finished picture: at the window's upper edge, in the middle, clear of the instruments and the touch buttons
struct FpsPlate {
    int fps = -1;                   // what is to be shown; -1: nothing
    GLuint program = 0, texture = 0;
    int drawn = -1;
    bool fails = false;

    template <class F> void draw(int window_w, int window_h, F corners)
    {
        if (fps < 0 || fails)
            return;
        if (!program) {
            const char *const names[] = {"a_corner", nullptr};
            program = gles_program(Enlarged::VS, Enlarged::COPY_FS, "the frame rate", names);
            fails = !program;
            if (fails)
                return;
            glGenTextures(1, &texture);
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        if (fps != drawn) {
            uint8_t plate[FPS_W * FPS_H * 4];
            fps_plate(drawn = fps, plate);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FPS_W, FPS_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, plate);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        const int times = std::max(1, window_h / 240), w = FPS_W * times, h = FPS_H * times;
        const float whole[4] = {0, 1, 1, -1};       // its top row is the first one
        glViewport((window_w - w) / 2, window_h - h, w, h);
        glUseProgram(program);
        Enlarged::run(program, texture, whole, corners);
    }

    void destroy(bool context_alive)
    {
        if (context_alive) {
            glDeleteProgram(program);
            glDeleteTextures(1, &texture);
        }
        const int was = fps;
        *this = FpsPlate();
        fps = was;
    }
};

struct GlesBackend : GpuBackend {
    int scale = 1;
    GpuBetter better;               // as it was asked for
    int window_w = 0, window_h = 0;
    bool stretch = false;
    GpuDisplay last = {};
    Television television;
    Enlarged enlarged;
    FpsPlate plate;
    std::vector<uint16_t> saved;    // VRAM while the application is away
    // Opaque and semi-transparent primitives in one draw: the result is the same but for bit 15 of what is drawn. Ends till the next race when somebody
    // asks for that: checks the mask, or looks at what was drawn as a texture.
    bool merge = true, may_merge = true;
    // The menu looks at bit 15 of what it has drawn. A race does not, it starts anew.
    // What it has drawn is taken back first: the race's textures lie there, and the game gives the end of some of them a row too far.
    void race() override
    {
        take_back();
        merge = may_merge;
    }
    virtual void take_back() = 0;                   // all that was drawn is as if it had been loaded
    void stop_merging(const char *why)
    {
        if (merge)
            port_log("gpu_gles: draws are no longer merged: %s", why);
        merge = false;
    }

    // Which kinds may share a draw, see Kind; false if these two may not.
    bool join(Kind &open, Kind next) const
    {
        const bool subtracts = open >= SUB_TEXTURED || next >= SUB_TEXTURED;
        if (open == next)
            return true;
        if (!merge || subtracts)
            return false;
        open = ADD_TEXTURED;
        return true;
    }

    virtual bool create() = 0;                      // at `scale`; what is there before is not freed
    virtual void destroy(bool context_alive) = 0;   // forgets the names of a context that is gone, or deletes them
    virtual bool alive() const = 0;

    // create() at this scale or, if there is no memory for that, at the highest lower one that works.
    bool create_at_most()
    {
        while (!create()) {
            destroy(true);
            if (scale == 1)
                return false;
            scale--;
            port_log("gpu_gles: once more with scale %d", scale);
        }
        return true;
    }

    // Where in the window the picture goes: 4:3 in its middle, as wide as gpu_wide() has made it, or all of it.
    void place(const GpuDisplay &d, int &w, int &h) const
    {
        w = window_w, h = window_h;
        if (stretch)
            return;
        const float shape = 4.0f / 3.0f / d.wide;       // a wide one has the window's, but for a pixel or a window just resized
        if (float(w) > float(h) * shape)
            w = std::min(w, int(lroundf(float(h) * shape)));
        else
            h = std::min(h, int(lroundf(float(w) / shape)));
    }
};

GlesBackend *gpu_gles2_new();
extern int g_highest_scale;             // see gpu_gles_pretend
extern bool g_snapshot_fits, g_few_bits;
extern bool g_skip_hidden;             // see gpu_gles_skip_hidden
extern bool g_true_depth;              // see gpu_gles_true_depth

struct Box {
    int x0, y0, x1, y1;         // x1, y1 are past the end
    bool empty() const { return x0 >= x1 || y0 >= y1; }
    bool meets(const Box &o) const { return x0 < o.x1 && o.x0 < x1 && y0 < o.y1 && o.y0 < y1; }
    Box cut(const Box &o) const { return {std::max(x0, o.x0), std::max(y0, o.y0), std::min(x1, o.x1), std::min(y1, o.y1)}; }
};

inline Box clip_of(const GpuStyle &s)
{
    return Box{s.clip_x0, s.clip_y0, s.clip_x1 + 1, s.clip_y1 + 1}.cut({0, 0, VRAM_W, VRAM_H});
}

// All that decides how a primitive goes into the piles but for the target, in a few numbers: this is asked for every polygon. look: the backend's own part
struct WayKey {
    uint64_t what, clip;
    float width, still;
    WayKey(const GpuStyle &s, Kind kind, unsigned look, uint32_t haze, bool solid, const Box &c, float width, float still)
        : what(uint64_t(haze) << 32 | look << 16 | unsigned(kind) << 8 | unsigned(solid) << 7 | unsigned(s.sky) << 6 | unsigned(s.page_y < 256) << 5 |
               (s.semi ? 1u << 4 | unsigned(s.textured) << 3 | unsigned(s.glow) << 2 | (s.blend & 3u) : 0u)),
          clip(uint64_t(uint16_t(c.x0)) << 48 | uint64_t(uint16_t(c.y0)) << 32 | uint64_t(uint16_t(c.x1)) << 16 | uint16_t(c.y1)), width(width), still(still)
    {
    }
    bool operator==(const WayKey &o) const { return what == o.what && clip == o.clip && width == o.width && still == o.still; }
};

// A rectangle of VRAM that may run over the edges, as up to four that do not: f(x, y, w, h, offset x, offset y).
template <class F> void wrapped(int x, int y, int w, int h, F f)
{
    x &= VRAM_W - 1;
    y &= VRAM_H - 1;
    w = std::min(w, VRAM_W);
    h = std::min(h, VRAM_H);
    for (int oy = 0; oy < h;) {
        int ty = (y + oy) % VRAM_H, th = std::min(h - oy, VRAM_H - ty);
        for (int ox = 0; ox < w;) {
            int tx = (x + ox) % VRAM_W, tw = std::min(w - ox, VRAM_W - tx);
            f(tx, ty, tw, th, ox, oy);
            ox += tw;
        }
        oy += th;
    }
}

// Half of an upright rectangle where u goes with x alone and v with y: the instruments, the letters, the pictures of the menus.
inline bool is_flat(const GpuVertex v[3])
{
    bool same_x = false, same_y = false;
    for (int i = 0; i < 3; i++) {
        const GpuVertex &a = v[i], &b = v[(i + 1) % 3];
        if ((a.x == b.x && a.u != b.u) || (a.y == b.y && a.v != b.v))
            return false;
        same_x |= a.x == b.x;
        same_y |= a.y == b.y;
    }
    return same_x && same_y;
}

// The pixels of a line: one for each step along its longer axis, place and colour rounded to the nearest, halves up, as in the software
// backend. Drawn as small rectangles they are the same ones whatever GL would make of a line. f(x, y, r, g, b)
template <class F> void line_pixels(const GpuVertex &a, const GpuVertex &b, F f)
{
    const int steps = std::max(std::abs(b.x - a.x), std::abs(b.y - a.y));
    for (int i = 0; i <= steps; i++) {
        auto mix = [&](int from, int to) {
            if (!steps)
                return from;
            int n = 2 * i * (to - from) + steps, d = 2 * steps;
            return from + n / d - (n % d < 0);
        };
        f(mix(a.x, b.x), mix(a.y, b.y), uint8_t(mix(a.r, b.r)), uint8_t(mix(a.g, b.g)), uint8_t(mix(a.b, b.b)));
    }
}

// attributes: names for the places 0, 1, ... of GLES 2 shaders, which cannot say them themselves; ends with nullptr
inline GLuint gles_program(const char *vs, const char *fs, const char *name, const char *const *attributes)
{
    auto compile = [&](GLenum type, const char *source) {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048] = "";
            glGetShaderInfoLog(shader, sizeof log, nullptr, log);
            port_log("gpu_gles: shader %s does not compile: %s", name, log);
        }
        return shader;
    };
    // whether it links is what counts: some drivers complain only then
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs), program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    for (GLuint i = 0; attributes && attributes[i]; i++)
        glBindAttribLocation(program, i, attributes[i]);
    glLinkProgram(program);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetProgramInfoLog(program, sizeof log, nullptr, log);
        port_log("gpu_gles: program %s does not link: %s", name, log);
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

inline bool gl_ok(const char *where)
{
    bool ok = true;
    // bounded: a lost context may report for ever
    for (int i = 0; i < 8; i++) {
        GLenum e = glGetError();
        if (e == GL_NO_ERROR)
            break;
        port_log("gpu_gles: GL error %04X %s", e, where);
        ok = false;
    }
    return ok;
}

inline GLuint gles_framebuffer(GLuint t)
{
    GLuint f = 0;
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gpu_gles: framebuffer incomplete, status %04X", status);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &f);
        return 0;
    }
    return f;
}

// glClear() of what is bound, that always does its work. That of PowerVR's drivers for ES 3.0 does not, says Chromium's list of driver faults, and with a
// context of ES 2 such a one may call itself 2.0: there a quad is drawn as well, over all of the viewport, which has to hold the target.
struct Clears {
    GLuint program = 0, quad = 0;       // 0 where glClear() is enough
    GLint colour = -1;

    void find()                         // in create()
    {
        *this = Clears();
        const char *const chip = reinterpret_cast<const char *>(glGetString(GL_RENDERER)), *const with = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (!chip || !with || !strstr(chip, "PowerVR") || !(strstr(with, "OpenGL ES 2.") || strstr(with, "OpenGL ES 3.0")))
            return;
        const char *const name[] = {"a_pos", nullptr};
        program = gles_program("attribute vec2 a_pos; void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }",
                               "precision mediump float; uniform vec4 u_colour; void main() { gl_FragColor = u_colour; }", "clear", name);
        colour = glGetUniformLocation(program, "u_colour");
        const float corners[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glGenBuffers(1, &quad);
        glBindBuffer(GL_ARRAY_BUFFER, quad);
        glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        port_log("gpu_gles: the driver's clearing is not to be relied on, what is cleared is drawn as well");
    }
    void destroy(bool context_alive)
    {
        if (context_alive)
            glDeleteProgram(program), glDeleteBuffers(1, &quad);
        *this = Clears();
    }

    void operator()(GLbitfield what) const
    {
        glClear(what);
        if (program)
            draw(what);
    }
    // All is left as it was: the callers know of a glClear() only. That this asks the driver so much counts for nothing on these few.
    void draw(GLbitfield what) const
    {
        GLint was_program, was_buffer, was_func, most, one[5];
        GLboolean mask[4];
        GLfloat of[4], far;
        void *at;
        glGetIntegerv(GL_CURRENT_PROGRAM, &was_program), glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &was_buffer), glGetIntegerv(GL_DEPTH_FUNC, &was_func);
        glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &most);
        glGetBooleanv(GL_COLOR_WRITEMASK, mask);
        glGetFloatv(GL_COLOR_CLEAR_VALUE, of), glGetFloatv(GL_DEPTH_CLEAR_VALUE, &far);
        const GLboolean blends = glIsEnabled(GL_BLEND), deep = glIsEnabled(GL_DEPTH_TEST);
        const GLenum parts[5] = {GL_VERTEX_ATTRIB_ARRAY_SIZE, GL_VERTEX_ATTRIB_ARRAY_TYPE, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, GL_VERTEX_ATTRIB_ARRAY_STRIDE, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING};
        for (int i = 0; i < 5; i++)
            glGetVertexAttribiv(0, parts[i], &one[i]);
        glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &at);
        uint32_t arrays = 0;
        for (GLuint i = 0; i < GLuint(std::min(most, 32)); i++) {
            GLint on = 0;
            glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &on);
            if (on)
                arrays |= 1u << i, glDisableVertexAttribArray(i);
        }

        glUseProgram(program);
        glUniform4fv(colour, 1, of);
        glBindBuffer(GL_ARRAY_BUFFER, quad);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glDisable(GL_BLEND);
        if (!(what & GL_COLOR_BUFFER_BIT))
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        if (what & GL_DEPTH_BUFFER_BIT)
            glEnable(GL_DEPTH_TEST), glDepthFunc(GL_ALWAYS), glDepthRangef(far, far);
        else
            glDisable(GL_DEPTH_TEST);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        glDepthRangef(0, 1);
        glDepthFunc(GLenum(was_func));
        (deep ? glEnable : glDisable)(GL_DEPTH_TEST);
        glColorMask(mask[0], mask[1], mask[2], mask[3]);
        if (blends)
            glEnable(GL_BLEND);
        glDisableVertexAttribArray(0);
        for (GLuint i = 0; i < 32; i++)
            if (arrays >> i & 1)
                glEnableVertexAttribArray(i);
        if (one[4]) {
            glBindBuffer(GL_ARRAY_BUFFER, GLuint(one[4]));
            glVertexAttribPointer(0, one[0], GLenum(one[1]), GLboolean(one[2]), one[3], at);
        }
        glBindBuffer(GL_ARRAY_BUFFER, GLuint(was_buffer));
        glUseProgram(glIsProgram(GLuint(was_program)) ? GLuint(was_program) : 0);     // a deleted one lasts as long as it is in use
    }
};
inline Clears gles_clears;

// ---- smooth edges -----------------------------------------------------------------------
// GL_EXT_multisampled_render_to_texture: the chip draws with several samples for a pixel in the small memory it has for a tile, and what comes
// out into the texture is their average. No memory for the samples is needed, and what the texture had before stays where nothing is drawn.
// Without the extension there are no smooth edges: textures of samples would take four times the memory of the picture, which is large already.
struct Multisample {
    using Attach = void(GL_APIENTRY *)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
    Attach attach = nullptr;
    GLsizei samples = 0;
    bool img = false;           // it is PowerVR's own extension

    static Multisample find()
    {
        Multisample m;
        const char *all = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        GLint most = 0;
        if (all && strstr(all, "GL_EXT_multisampled_render_to_texture")) {
            m.attach = reinterpret_cast<Attach>(eglGetProcAddress("glFramebufferTexture2DMultisampleEXT"));
            glGetIntegerv(0x8D57, &most);       // GL_MAX_SAMPLES_EXT
        } else if (all && strstr(all, "GL_IMG_multisampled_render_to_texture")) {
            m.attach = reinterpret_cast<Attach>(eglGetProcAddress("glFramebufferTexture2DMultisampleIMG"));
            m.img = true;
            glGetIntegerv(0x9135, &most);       // GL_MAX_SAMPLES_IMG
        }
        m.samples = std::min(most, 4);
        if (m.samples < 2)
            m.attach = nullptr;
        return m;
    }

    GLuint framebuffer(GLuint texture) const
    {
        GLuint f = 0;
        glGenFramebuffers(1, &f);
        glBindFramebuffer(GL_FRAMEBUFFER, f);
        attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0, samples);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            return f;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &f);
        return 0;
    }

    // Tried out on a small picture, as some drivers have the extension and draw wrong with it (Adreno 4xx and 5xx with Android 5 to 8, says
    // Chromium's list of driver faults). What is there has to stay, a slanting edge has to have pixels between the two colours, and a second
    // round has to find the first one's picture. The caller has set the plain state, with vertex array 0.
    bool works() const
    {
        constexpr int SIZE = 64;
        const char *const name[] = {"a_pos", nullptr};
        const GLuint program = gles_program("attribute vec2 a_pos; void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }",
                                            "precision mediump float; void main() { gl_FragColor = vec4(1.0); }", "edges", name);
        GLuint t = 0;
        glActiveTexture(GL_TEXTURE0);
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SIZE, SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        const GLuint plain = gles_framebuffer(t), smooth = framebuffer(t);
        bool good = program && plain && smooth;
        if (good) {
            glViewport(0, 0, SIZE, SIZE);
            glBindFramebuffer(GL_FRAMEBUFFER, plain);
            glClearColor(0, 0, 1, 1);
            gles_clears(GL_COLOR_BUFFER_BIT);
            glBindFramebuffer(GL_FRAMEBUFFER, smooth);
            const float corners[6] = {-1, -1, 0.9f, -1, -1, 0.7f};
            glUseProgram(program);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glDisableVertexAttribArray(0);
            glBindFramebuffer(GL_FRAMEBUFFER, plain);
            uint8_t pixels[SIZE * SIZE * 4] = {};
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            glBindFramebuffer(GL_FRAMEBUFFER, smooth);
            glEnable(GL_SCISSOR_TEST);
            glScissor(48, 48, 16, 16);
            glClearColor(1, 0, 0, 1);
            gles_clears(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_FRAMEBUFFER, plain);
            glReadPixels(0, 0, SIZE, SIZE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            auto is = [&](int x, int y, int r, int g, int b) {
                const uint8_t *p = &pixels[(y * SIZE + x) * 4];
                return std::abs(p[0] - r) < 2 && std::abs(p[1] - g) < 2 && std::abs(p[2] - b) < 2;
            };
            int between = 0;
            for (int i = 0; i < SIZE * SIZE; i++)
                between += pixels[i * 4 + 1] > 40 && pixels[i * 4 + 1] < 215;
            good = is(4, 4, 255, 255, 255) && is(40, 60, 0, 0, 255) && is(60, 40, 0, 0, 255) && is(56, 56, 255, 0, 0) && between > 20 && between < 200;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        const GLuint both[2] = {plain, smooth};
        glDeleteFramebuffers(2, both);
        glDeleteTextures(1, &t);
        glDeleteProgram(program);
        return gl_ok("trying smooth edges") && good;
    }
};
