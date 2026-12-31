// What spares the chip work without a change of what is seen, for both GLES backends:
//  - The two pictures of a race have targets of their own, no larger than they are (Stage). A chip that draws in tiles fetches and stores all of
//    its target, and the whole of VRAM is seven times as large as what is shown.
//  - A smooth texture is made ready by the processor once, in the colours of its CLUT (Ready). Then the chip's own filter mixes the four texels
//    in one look at the texture; else the shader takes eight, each after some arithmetic.
//  - What of a race's picture will be covered is not painted (Depth). The game paints from the far to the near, everything over everything: near
//    half of what it paints is not seen in the end.
// And with true depth (Layer) a race's world is not painted in the game's order alone, which puts each polygon before or behind another as a whole.
// Include a GL header before it.
#pragma once
#include "gles_common.h"

// Of the texture that has the smooth ones, made ready. A race's fit into the small one. While the chip still draws with a texture, some drivers
// copy all of it to change a piece: the less there is, the better.
constexpr int READY_SMALL = 1024, READY_LARGE = 2048;

// ---- cells -----------------------------------------------------------------------
// The cells of a line are the bits of a number, the first the lowest.
inline uint64_t up_to(int cell) { return cell >= 64 ? ~0ull : (1ull << cell) - 1; }
inline uint64_t touched(int x0, int x1) { return up_to((x1 + 15) >> 4) & ~up_to(x0 >> 4); }       // of the pixels [x0, x1), at least one
inline uint64_t whole(int x0, int x1) { return up_to(x1 >> 4) & ~up_to((x0 + 15) >> 4); }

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

// ---- what is waiting to be drawn ----------------------------------------------------
// Like std::vector, but more() gives room without writing anything there first: it is asked for with every polygon.
template <class T> struct Row {
    T *at = nullptr;
    size_t count = 0, room = 0;
    Row() = default;
    Row(const Row &) = delete;
    Row &operator=(const Row &) = delete;
    ~Row() { free(at); }
    size_t size() const { return count; }
    void clear() { count = 0; }
    void swap(Row &other) { std::swap(at, other.at), std::swap(count, other.count), std::swap(room, other.room); }
    T *more(size_t n)
    {
        if (count + n > room) {
            room = (count + n) * 2;
            at = static_cast<T *>(realloc(at, room * sizeof(T)));
            if (!at)
                abort();
        }
        T *to = at + count;
        count += n;
        return to;
    }
};

// The numbers of the vertices that make the triangles; the vertices are elsewhere
template <class Batch> struct Pile {
    Row<uint32_t> order;
    std::vector<Batch> batches;         // the last one is open if is_open; first and count are of `order`
    bool is_open = false;

    void close()
    {
        if (is_open)
            batches.back().count = order.size() - batches.back().first;
        is_open = false;
    }
    void clear()
    {
        order.clear(), batches.clear();
        is_open = false;
    }
    // A polygon of 3 corners or 4, the second triangle being 1 2 3; n: the first one's number
    void numbers(uint32_t n, int corners)
    {
        uint32_t *o = order.more(corners == 4 ? 6 : 3);
        o[0] = n, o[1] = n + 1, o[2] = n + 2;
        if (corners == 4)
            o[3] = n + 1, o[4] = n + 2, o[5] = n + 3;
    }
};

// A part of what waits. In the first there is no true depth, see Depth. Each of the others is a view of the world, and what is flat and comes after
// it. There every sample first gets the depth of what is nearest, by all that is not seen through. Then all is painted as the game has it, the solid
// ones before the rest, but where something is farther than that by more than a hand's breadth: what lies on the road or on a car is hardly farther
// than the thing itself, and so the game's order still says which of those is seen.
// The cars are never with the solid ones: a wheel lies just behind the body, and the game's order is right there. And a view may have several parts:
// solid ones that come after a shadow or smoke, which may be much farther than what they are seen on, are not to be painted before it. The depths
// are there once, for all the parts.
struct Layer {
    bool real = false, goes_on = false;         // goes_on: a further part of the view before it
    Box clip = {0, 0, 0, 0};                    // what a view is known by
    float width = 1, still = 0;
    size_t solids = 0, rest = 0, fronts = 0;    // where its batches begin; `fronts`: those of the whole view
    bool resumes = false;                       // the first one: its view has been drawn in part, and the depths of that are still there
};

// The numbers of all for one buffer: the solid ones, those of the first layer without true depth turned round, from the last to the first; the
// others; and those of the others that are not seen through. To: 16 bits, if that is enough, or 32
template <class P, class To> void order_of(const P &solids, size_t turned, const P &rest, const P &fronts, std::vector<To> &to)
{
    const size_t n = solids.order.size(), m = rest.order.size(), f = fronts.order.size();
    to.resize(n + m + f);
    To *out = to.data();
    const uint32_t *from = solids.order.at;
    for (size_t i = 0; i < turned; i += 3)
        for (size_t k = 0; k < 3; k++)
            out[turned - 3 - i + k] = To(from[i + k]);
    const auto put = [](To *into, const uint32_t *of, size_t count) {      // with nothing but these: then the compiler does many at once
        for (size_t i = 0; i < count; i++)
            into[i] = To(of[i]);
    };
    put(out + turned, from + turned, n - turned), put(out + n, rest.order.at, m), put(out + n + m, fronts.order.at, f);
}

// ---- what is hidden -----------------------------------------------------------------
// The order of the game's list is what says who covers whom; the depths that the game has are not looked at. A solid triangle, one without
// holes and nothing seen through it, gets the next number, and it is its depth. The solid ones are drawn first, the last of them before all others: whatever
// of an earlier one is behind it is not painted, and most chips see that before they run the shader. Then all others in their order, with the
// number of the last solid one before them: not where a later solid one is. So every sample ends with what it had when all was painted over.
struct Depth {
    using Storage = void(GL_APIENTRY *)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    using Discard = void(GL_APIENTRY *)(GLenum, GLsizei, const GLenum *);
    bool on = false;
    Storage storage = nullptr;          // for several samples a pixel
    Discard discard = nullptr;          // the depths are of no use after the draws: then a chip with tiles never writes them to memory
    bool fine = false;                  // 24 bits; else 16
    // An Adreno has coarse depths, a value for each block of pixels, and leaves out what lies behind them before anything is done for its pixels (LRZ).
    // A draw that writes depth with the colours masked off makes it give them up till the next clear. So there what only gives its depth writes a
    // colour, too: each such pixel is painted after that by the very thing whose depth it has. Other chips are quicker without, and so are the Adrenos
    // before the 500s, which have no such depths.
    bool paints = false;
    static constexpr int MOST = 32000;  // numbers: 16 bits, two steps for each
    // As gl_Position.z / w: for the solid one with this number, or for the others that come after it. Those are one step nearer, never at the same
    // depth and never at the near plane: there the chip's rounding would decide.
    static float at(int number, bool solid) { return float(number * 2 + !solid) * (2.0f / 65535) - 1; }

    // True depth, also as gl_Position.z / w: it goes with 1 / z, so it is right all over a polygon by what it is at the corners. z as in Exact, 64 a
    // metre. What is painted is taken for nearer than it is, or the nearest for farther, by a share of its depth, but no more than so much and a
    // smaller share. The start line lies 2 to 4 cm under the road, tyre marks up to 30. The game's shadows lie deeper, the glow around a lamp stands
    // in the middle of the car, and smoke is flat pictures that stand half in the road.
    struct Slack {
        float share, most, more;
        float at(float z) const { return std::min(z * share, most + z * more); }
    };
    static constexpr Slack NEAREST = {0.015f, 8, 0.0012f}, NONE = {0, 0, 0}, MARK = {0.02f, 20, 0.002f}, SHADOW = {0.1f, 26, 0.04f}, GLOW = {0.25f, 96, 0.02f},
                           SMOKE = {0.3f, 256, 0};
    static constexpr float SKY = -1 + 1e-5f, FLAT = 0.99f;      // behind all, and over all
    float front() const { return fine ? 8.0f : 16.0f; }         // nothing is nearer than half of this
    float real(float z, const Slack &s) const { return std::min(front() / (z - s.at(z)) - 1, 0.98f); }
    static const Slack &slack(const GpuStyle &s, float least, float most)
    {
        static constexpr Slack all[] = {NONE, MARK, SHADOW, GLOW, SMOKE};
        return all[!s.semi ? 0 : s.blend == 2 ? 2 : !s.textured ? 3 : most <= least * 1.002f ? 4 : s.blend == 1 ? 0 : 1];     // 1: the light on a car
    }
    static bool wide(const GpuStyle &s, float least, float most) { return s.semi && (s.blend == 2 || !s.textured || most <= least * 1.002f); }

    static Depth find(const Multisample &several)
    {
        Depth d;
        const char *all = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS)), *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        const char *chip = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        // Adreno 4xx loses what was drawn, says Chromium's list of driver faults
        if (chip && strstr(chip, "Adreno (TM) 4"))
            d.discard = nullptr;
        else if (all && strstr(all, "GL_EXT_discard_framebuffer"))
            d.discard = reinterpret_cast<Discard>(eglGetProcAddress("glDiscardFramebufferEXT"));
        else if (version && strstr(version, "OpenGL ES 3"))
            d.discard = reinterpret_cast<Discard>(eglGetProcAddress("glInvalidateFramebuffer"));
        if (several.attach)
            d.storage = reinterpret_cast<Storage>(eglGetProcAddress(several.img ? "glRenderbufferStorageMultisampleIMG" : "glRenderbufferStorageMultisampleEXT"));
        d.on = !several.attach || d.storage;
        d.fine = (version && strstr(version, "OpenGL ES 3")) || (all && strstr(all, "GL_OES_depth24"));
        const char *const adreno = chip ? strstr(chip, "Adreno") : nullptr, *const series = adreno ? strpbrk(adreno, "0123456789") : nullptr;
        d.paints = adreno && !(series && *series < '5');
        return d;
    }

    // Gives the framebuffer that is bound a buffer for depths; 0 if it cannot be drawn into then.
    GLuint attach(int w, int h, GLsizei samples)
    {
        if (fine) {
            if (const GLuint b = attach(w, h, samples, 0x81A6))         // GL_DEPTH_COMPONENT24
                return b;
            while (glGetError() != GL_NO_ERROR) {}
            fine = false;
        }
        return attach(w, h, samples, GL_DEPTH_COMPONENT16);
    }
    GLuint attach(int w, int h, GLsizei samples, GLenum format) const
    {
        GLuint b = 0;
        glGenRenderbuffers(1, &b);
        glBindRenderbuffer(GL_RENDERBUFFER, b);
        if (samples)
            storage(GL_RENDERBUFFER, samples, format, w, h);
        else
            glRenderbufferStorage(GL_RENDERBUFFER, format, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, b);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            return b;
        glDeleteRenderbuffers(1, &b);
        return 0;
    }

    // Once the draws into the framebuffer that is bound are done
    void leave() const
    {
        const GLenum depth = GL_DEPTH_ATTACHMENT;
        if (discard)
            discard(GL_FRAMEBUFFER, 1, &depth);
    }

    // Tried out on a small picture, as with smooth edges: a driver that has all of it may still draw wrong. The caller has set the plain state.
    bool works(const Multisample &several)
    {
        constexpr int SIZE = 64;
        const char *const name[] = {"a_pos", nullptr};
        const GLuint program = gles_program("attribute vec3 a_pos; void main() { gl_Position = vec4(a_pos, 1.0); }",
                                            "precision mediump float; uniform vec4 u_colour; void main() { gl_FragColor = u_colour; }", "depth", name);
        GLuint t = 0, depth = 0;
        glActiveTexture(GL_TEXTURE0);
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SIZE, SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        const GLuint plain = gles_framebuffer(t), deep = several.attach ? several.framebuffer(t) : gles_framebuffer(t);
        if (deep) {
            glBindFramebuffer(GL_FRAMEBUFFER, deep);
            depth = attach(SIZE, SIZE, several.attach ? several.samples : 0);
        }
        bool good = program && plain && deep && depth;
        if (good) {
            glViewport(0, 0, SIZE, SIZE);
            begin(true);
            glUseProgram(program);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glEnableVertexAttribArray(0);
            const auto draw = [&](float x0, float x1, int number, bool solid, float r, float g, float b) {
                const float z = at(number, solid), corners[12] = {x0, -1, z, x1, -1, z, x0, 1, z, x1, 1, z};
                glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, corners);
                glUniform4f(glGetUniformLocation(program, "u_colour"), r, g, b, 1);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            };
            draw(-1, 0, MOST, true, 1, 0, 0);             // the later one, on the left half
            draw(-1, 1, MOST - 1, true, 0, 1, 0);         // is over this
            others();
            draw(-1, 1, MOST - 2, false, 1, 1, 1);         // behind both
            draw(-0.5f, 0.5f, MOST - 1, false, 0, 0, 1);   // over the second only
            leave();
            glDisable(GL_DEPTH_TEST);
            glDisableVertexAttribArray(0);
            glBindFramebuffer(GL_FRAMEBUFFER, plain);
            uint8_t pixels[SIZE * SIZE * 4] = {};
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, SIZE, SIZE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            for (int i = 0; i < SIZE * SIZE; i++) {
                const int x = i % SIZE;
                const uint8_t want[3] = {uint8_t(x < 32 ? 255 : 0), uint8_t(x >= 48 ? 255 : 0), uint8_t(x >= 32 && x < 48 ? 255 : 0)};
                good = good && !memcmp(&pixels[i * 4], want, 3);
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        const GLuint both[2] = {plain, deep};
        glDeleteFramebuffers(2, both);
        glDeleteRenderbuffers(1, &depth);
        glDeleteTextures(1, &t);
        glDeleteProgram(program);
        return gl_ok("trying depths") && good;
    }

    // Before the solid ones. The chip need not fetch depths that are cleared, nor colours. depths: false if those that are there are wanted
    static void begin(bool colour, bool depths = true)
    {
        glDepthMask(GL_TRUE);
        glClearDepthf(0);
        if (colour || depths)
            gles_clears((depths ? GL_DEPTH_BUFFER_BIT : 0) | (colour ? GL_COLOR_BUFFER_BIT : 0));
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
    }
    // And before the others
    static void others() { glDepthMask(GL_FALSE); }

    // True depth: first what is nearest, a little farther than it is (BACK_GLSL); then all of it. again: another view has been here, see Share
    void begin_nearest(bool again) const
    {
        glDepthMask(GL_TRUE);
        if (again) {
            glDisable(GL_SCISSOR_TEST);
            gles_clears(GL_DEPTH_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
        }
        glDepthFunc(GL_GEQUAL);
        if (!paints)
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    }
    void end_nearest() const
    {
        glDepthMask(GL_FALSE);
        if (!paints)
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
};

// For the vertex shaders: Depth::real() of what is as much farther as Depth::NEAREST says. u_back: 0, or Depth::front()
const char *const BACK_GLSL = R"(
uniform highp float u_back;
highp float deep()
{
    highp float z = a_pos.z * 65536.0;
    return u_back > 0.0 ? min(u_back / (z + min(z * 0.015, 8.0 + z * 0.0012)) - 1.0, 0.98) : a_pos.w;
}
)";

// For the solid ones of a view: only where they are. The place is reckoned as in the shaders that paint them, to come out the same.
const char *const COVER_VS = R"(
attribute vec4 a_pos;
uniform vec2 u_size;
uniform vec2 u_squeeze;
invariant gl_Position;
BACK_HERE
void main()
{
    vec2 at = vec2(a_pos.x * u_squeeze.x + u_squeeze.y, a_pos.y);
    gl_Position = vec4((at / u_size * 2.0 - 1.0) * a_pos.z, deep() * a_pos.z, a_pos.z);
}
)";
inline std::string with_back(std::string shader) { return shader.replace(shader.find("BACK_HERE"), strlen("BACK_HERE"), BACK_GLSL); }
const char *const COVER_FS = "precision mediump float; void main() { gl_FragColor = vec4(0.0); }";

// A target for one of the two pictures that the game draws by turns. It begins when such a picture gets one colour. While it
// is live it is the newest side: all its cells count as drawn, and whoever wants them in `picture` or in vram has it put there first, by land().
struct Stage {
    Box area = {0, 0, 0, 0};
    GLuint texture = 0, fbo = 0;
    GLuint draws = 0, depth = 0;    // for drawing: with several samples a pixel, with depths, or neither, and then it is 0
    bool live = false;
    bool fresh = false;             // it is to be cleared before anything is drawn: then the chip need not fetch what was there
    Box half = {0, 0, 0, 0};        // of two players' picture: this one is filled anew, and that still waits to be drawn
    float colour[4] = {};
};

struct FastGles : GlesBackend {
    std::vector<uint16_t> vram = std::vector<uint16_t>(size_t(VRAM_W) * VRAM_H);
    Cells drawn;                        // here something was drawn that vram has not
    uint32_t version[VRAM_H] = {};      // of a line of vram
    uint32_t news = 1;                  // goes up when vram has something new, or `drawn` has
    uint32_t block_news[32] = {};       // and what it was then, for each block of 64 x 256: a texture on other ones is as it was
    // The blocks that an area lies in, as bits
    static uint32_t blocks_of(const Box &b)
    {
        if (b.empty())
            return 0;
        const uint32_t row = (2u << ((b.x1 - 1) >> 6)) - (1u << (b.x0 >> 6));
        return (b.y0 < 256 ? row : 0) | (b.y1 > 256 ? row << 16 : 0);
    }
    void now_new(const Box &b)
    {
        news++;
        for (uint32_t left = blocks_of(b); left; left &= left - 1)
            block_news[__builtin_ctz(left)] = news;
    }
    bool is_new(uint32_t blocks, uint32_t since) const
    {
        for (uint32_t left = blocks; left; left &= left - 1)
            if (int32_t(block_news[__builtin_ctz(left)] - since) > 0)
                return true;
        return false;
    }
    uint32_t moves = 1;                 // goes up when a ready texture gets another place
    float step = 8.0f / 255;            // of 31, in the picture

    Multisample several;                // how to draw with several samples a pixel
    Depth hidden;                       // how to leave out what is hidden
    int number = 0;                     // of the last solid one that waits
    std::vector<Layer> layers;          // of what waits
    bool real = false;                  // the primitive that is being made has true depth
    float depth_now = 0;                // and else this one
    float least_now = 0, most_now = 0;  // its depths, see depths_of()
    float reach_now = 0;                // and how large it is, in the same units
    Depth::Slack slack_now = Depth::NONE;
    Depth::Slack slack_out = Depth::NONE;       // of the outer corners of a glow
    int parts = 0;                      // of the last view
    bool parted = false;                // the next solid one is to begin another
    bool halfway = false;               // submit() is called in the middle of a view, only because there is no room: its depths are not thrown away
    Layer left;                         // and that view, for what comes next; else not `real`
    static constexpr int MOST_PARTS = 40, MOST_SMOKY = 16;
    GLuint cover_program = 0;
    GLint cover_squeeze = -1;
    GLuint smooth_fbo = 0;              // the picture again, for drawing with several samples a pixel; 0 without smooth edges
    GLuint readies = 0;                 // 0: there are none
    int ready_size = READY_SMALL;
    unsigned since_full = SOON;             // pictures since it was full; if that is not long ago it is too small
    static constexpr unsigned SOON = 3600;
    bool no_larger = false;             // there was no memory for the large one

    // ---- what a backend does its own way -------------------------------------------
    virtual void submit() = 0;                                  // draws all that waits
    virtual void plain() = 0;                                   // the state that every pass wants
    virtual GLuint stage_texture(int w, int h) = 0;             // like the picture, but of this size
    virtual void from_stage(const Stage &s) = 0;                // copies it into the picture of all VRAM
    virtual void to_stage_from_picture(const Stage &s) = 0;     // and the other way
    virtual void into_picture(const Box &b) = 0;                // the picture of all VRAM is to have the newest there
    virtual void whole_drawn(const Box &b) = 0;                 // the picture is the newer side in all of it now
    virtual bool fetch(const Box &b, bool texels) = 0;          // vram is to have the newest there; false if it cannot. texels: else a CLUT

    bool glows() const override { return true; }

    // As gl_Position.z / w of a corner of it; z as in Exact
    float depth_of(float z) const { return real ? hidden.real(z, slack_now) : depth_now; }
    float depth_out(float z) const { return real ? hidden.real(z, slack_out) : depth_now; }     // the same of an outer corner of a glow

    // Before begin(), of what has exact points
    void depths_of(const GpuVertex *v, int count)
    {
        least_now = most_now = v[0].exact.z;
        for (int i = 1; i < count; i++)
            least_now = std::min(least_now, v[i].exact.z), most_now = std::max(most_now, v[i].exact.z);
        float across = 0;
        for (int i = 1; i < count; i++)
            across = std::max(across, std::max(std::fabs(v[i].exact.x - v[0].exact.x), std::fabs(v[i].exact.y - v[0].exact.y)));
        reach_now = across * least_now / 256;       // 256: about what the game's lens is, in pixels
    }
    void depths_of(const float *x, const float *y, const float *z, int count)      // the same
    {
        least_now = most_now = z[0];
        float across = 0;
        for (int i = 1; i < count; i++) {
            least_now = std::min(least_now, z[i]), most_now = std::max(most_now, z[i]);
            across = std::max(across, std::max(std::fabs(x[i] - x[0]), std::fabs(y[i] - y[0])));
        }
        reach_now = across * least_now / 256;
    }
    // After depths_of() and with the layer open: for what is seen through that is another for each polygon
    void slack_of(const GpuStyle &s)
    {
        slack_now = Depth::slack(s, least_now, most_now);
        // A street lamp's glow is as large as a house, and stands beside a wall. The farther out the more: these are the shares that its parts have
        // when it is made of rings.
        if (s.glow)
            slack_out = slack_now, slack_now.most = std::max(slack_now.most, reach_now * 0.1f), slack_out.most = std::max(slack_out.most, reach_now * 0.4f);
        else if (s.semi && !s.textured)
            slack_now.most = std::max(slack_now.most, reach_now);
        parted |= real && Depth::wide(s, least_now, most_now) && parts < (s.blend == 2 ? MOST_PARTS : MOST_SMOKY);
    }

    // The layer for a primitive that is to be drawn into a target with depths; close_all() is asked to close the batches if a new one begins.
    // solid: it may go with the solid ones. Returns whether it is to.
    template <class P, class C> bool into_layer(const GpuStyle &s, bool exact, bool solid, const Box &clip, float width, float still, const P &solids, const P &rest, const P &fronts, C close_all)
    {
        const bool view = exact && !s.flat && g_true_depth;
        if (layers.empty() && left.real) {
            layers.push_back({true, false, left.clip, left.width, left.still, 0, 0, 0, true});
            parts = 0, parted = false;
        }
        left.real = false;
        const bool same = !layers.empty() && layers.back().real && !memcmp(&layers.back().clip, &clip, sizeof clip) && layers.back().width == width && layers.back().still == still;
        if (layers.empty() || (view && !same)) {
            close_all();
            layers.push_back({view, false, clip, width, still, solids.batches.size(), rest.batches.size(), fronts.batches.size()});
            parts = 0, parted = false;
        }
        real = view && !s.sky;
        if (!in_view())
            return solid && g_skip_hidden;
        // The sky's parts lie over one another as the game has them. The cars' textures are in the lower half of VRAM and the track's in the upper one.
        solid = solid && real && s.page_y < 256;
        if (solid && parted) {
            close_all();
            layers.push_back({true, true, clip, width, still, solids.batches.size(), rest.batches.size(), layers.back().fronts});
            parts++, parted = false;
        }
        slack_of(s);
        return solid;
    }
    bool in_view() const { return !layers.empty() && layers.back().real; }
    // Of what has no true depth
    float depth_without(bool sky, bool solid) const { return !in_view() ? Depth::at(number, solid) : sky ? Depth::SKY : Depth::FLAT; }

    // What a view may use of the depths there are. A clear in the middle of a pass costs a chip with tiles its coarse depths, and some the whole pass. So a
    // view that lies over another one, as the mirror's does, has a share of its own, nearer than all of that one's; those beside one another, as two
    // players', have all. The first gets the most: it goes much farther than the mirror's. clear: there are too few bits for that, part of a view has
    // been drawn before this submit() or will be after it, or what is there is not of a view.
    struct Share {
        float from = 0, to = 1;
        bool clear = false;
        int level = 0;
    };
    std::vector<Share> shares;          // of each of `layers`
    static constexpr int MOST_SHARES = 1;       // after the first
    static constexpr float FIRST_SHARE = 0.75f;
    static bool meet(const Layer &a, const Layer &b)
    {
        return !a.real || !b.real || (a.clip.y0 < b.clip.y1 && b.clip.y0 < a.clip.y1 &&
                                      (a.width != b.width || a.still != b.still || (a.clip.x0 < b.clip.x1 && b.clip.x0 < a.clip.x1)));
    }
    void share_out()
    {
        shares.assign(layers.size(), Share());
        int most = 0;
        size_t since = 0;               // the last clear
        const bool parts_of = hidden.fine && !halfway && !layers[0].resumes;
        for (int turn = parts_of ? 0 : 1; turn < 2; turn++) {
            most = 0, since = 0;
            for (size_t k = 0; k < layers.size(); k++) {
                Share &s = shares[k] = Share();
                if (layers[k].goes_on) {
                    s = shares[k - 1], s.clear = false;
                    continue;
                }
                if (k + 1 < layers.size() && !layers[k + 1].goes_on && layers[k + 1].solids == layers[k].solids && layers[k + 1].rest == layers[k].rest)
                    continue;           // nothing came
                bool anew = false;
                for (size_t i = since; i < k; i++)      // one without true depth has written some only if it has solid ones
                    if (!layers[i].goes_on && (layers[i].real || layers[i + 1].solids > layers[i].solids) && layers[k].real && meet(layers[i], layers[k]))
                        s.level = std::max(s.level, shares[i].level + 1), anew = anew || !layers[i].real;
                if (anew || (turn && s.level))
                    s.level = 0, s.clear = true, since = k;
                most = std::max(most, s.level);
            }
            if (most <= MOST_SHARES)
                break;
        }
        const float each = (1 - FIRST_SHARE) / float(std::max(most, 1));
        for (Share &s : shares)
            if (most)
                s.from = s.level ? FIRST_SHARE + each * float(s.level - 1) : 0, s.to = s.level == most ? 1 : FIRST_SHARE + each * float(s.level);
    }

    // For those that only give their depth the order is of no account. So the ones for one program go together, and of these the kept corners and the loose
    // ones: that makes a few draws of what were dozens. key(state): which program; loose(number): of a corner
    template <class P, class Key, class Loose> void gather(P &fronts, P &gathered, Key key, Loose loose)
    {
        if (fronts.batches.size() < 2)
            return;
        gathered.clear();
        size_t k = 0;
        while (k < layers.size()) {
            size_t whole = k + 1;
            while (whole < layers.size() && layers[whole].goes_on)
                whole++;
            const size_t begin = layers[k].fronts, end = whole == layers.size() ? fronts.batches.size() : layers[whole].fronts, now = gathered.batches.size();
            for (size_t i = begin; i < end; i++) {
                bool had = false;
                for (size_t j = begin; j < i && !had; j++)
                    had = key(fronts.batches[j].state) == key(fronts.batches[i].state);
                if (had)
                    continue;
                gathered.batches.push_back({fronts.batches[i].state, gathered.order.size(), 0});
                for (int which = 0; which < 2; which++)
                    for (size_t j = i; j < end; j++)
                        if (key(fronts.batches[j].state) == key(fronts.batches[i].state)) {
                            const uint32_t *from = fronts.order.at + fronts.batches[j].first;
                            for (size_t n = 0; n < fronts.batches[j].count; n += 3)
                                if (loose(from[n]) == bool(which))
                                    memcpy(gathered.order.more(3), from + n, 3 * sizeof *from);
                        }
                gathered.batches.back().count = gathered.order.size() - gathered.batches.back().first;
            }
            for (size_t i = k; i < whole; i++)
                layers[i].fronts = now;
            k = whole;
        }
        gathered.order.swap(fronts.order), gathered.batches.swap(fronts.batches);
    }

    // Draws all that waits from the buffer that order_of() has made the numbers for:
    //   to(state)                  binds the target
    //   use(state)                 the state and the program for a batch, false if nothing of it is seen
    //   cover(state)               the same with the program for what is only to give its depth
    //   draw(first, count)         some of the numbers
    //   others(batch, first)       draws one of `rest`
    //   front(batch, first)        gives the depths of one of `fronts`
    template <class P> size_t turned(const P &solids) const
    {
        if (layers.empty())
            return solids.order.size();
        return layers[0].real ? 0 : layers.size() > 1 && layers[1].solids < solids.batches.size() ? solids.batches[layers[1].solids].first : solids.order.size();
    }
    template <class P, class To, class Use, class Cover, class Draw, class Others, class Front>
    void draw_layers(const P &solids, const P &rest, const P &fronts, To to, Use use, Cover cover, Draw draw, Others others, Front front)
    {
        const size_t after = solids.order.size(), last = after + rest.order.size(), backwards = turned(solids);
        if (layers.empty())
            layers.push_back(Layer());
        share_out();
        float share_from = 0, share_to = 1;
        for (size_t k = 0; k < layers.size(); k++) {
            const Layer &l = layers[k];
            const Share &share = shares[k];
            const bool ends = k + 1 == layers.size();
            const size_t solids_end = ends ? solids.batches.size() : layers[k + 1].solids, rest_end = ends ? rest.batches.size() : layers[k + 1].rest;
            size_t whole = k + 1;               // the end of its view
            while (whole < layers.size() && layers[whole].goes_on)
                whole++;
            const size_t covers_end = whole == layers.size() ? solids.batches.size() : layers[whole].solids, fronts_end = whole == layers.size() ? fronts.batches.size() : layers[whole].fronts;
            if (l.solids == solids_end && l.rest == rest_end && (l.goes_on || whole == k + 1))
                continue;
            // All that waits is for one target if that has depths; see `elsewhere` in the backends.
            const auto &state = l.solids < covers_end ? solids.batches[l.solids].state : rest.batches[l.rest].state;
            to(state);
            if (share.from != share_from || share.to != share_to)
                share_from = share.from, share_to = share.to, glDepthRangef(share_from, share_to);
            if (!l.real) {
                for (size_t i = solids_end; i-- > l.solids;)
                    if (use(solids.batches[i].state))
                        draw(backwards - solids.batches[i].first - solids.batches[i].count, solids.batches[i].count);
                if (state.stage >= 0 && stages[state.stage].depth)
                    Depth::others();
            } else {
                if (!l.goes_on) {
                    hidden.begin_nearest(share.clear);
                    if (l.solids < covers_end && cover(state))
                        draw(solids.batches[l.solids].first, solids.batches[covers_end - 1].first + solids.batches[covers_end - 1].count - solids.batches[l.solids].first);
                    for (size_t i = l.fronts; i < fronts_end; i++)
                        front(fronts.batches[i], last + fronts.batches[i].first);
                    hidden.end_nearest();
                }
                for (size_t i = l.solids; i < solids_end; i++)
                    if (use(solids.batches[i].state))
                        draw(solids.batches[i].first, solids.batches[i].count);
            }
            for (size_t i = l.rest; i < rest_end; i++)
                others(rest.batches[i], after + rest.batches[i].first);
        }
        if (share_from != 0 || share_to != 1)
            glDepthRangef(0, 1);
        layers.clear();
    }

    // vram has something new there.
    void written(const Box &b)
    {
        now_new(b);
        for (int y = b.y0; y < b.y1; y++)
            version[y]++;
    }
    // Something is to be drawn there.
    void draws_in(const Box &b)
    {
        const uint64_t all = touched(b.x0, b.x1);
        uint64_t first = 0;
        for (int y = b.y0; y < b.y1; y++) {
            first |= all & ~drawn.line[y];
            drawn.line[y] |= all;
        }
        if (first)
            now_new(b);
    }

    // ---- targets of their own -----------------------------------------------------
    Stage stages[2];
    bool no_stages = false;
    int landings = 0, steady = 0;       // how often one was put back, and pictures shown since. The menus do so much with a picture that it is of no use
    static constexpr int MOST_LANDINGS = 8, STEADY = 120;

    static bool holds(const Box &a, const Box &b) { return a.x0 <= b.x0 && a.y0 <= b.y0 && a.x1 >= b.x1 && a.y1 >= b.y1; }

    void drop(Stage &s, bool context_alive)
    {
        if (context_alive) {
            glDeleteFramebuffers(1, &s.fbo);
            glDeleteFramebuffers(1, &s.draws);
            glDeleteRenderbuffers(1, &s.depth);
            glDeleteTextures(1, &s.texture);
        }
        s = Stage();
    }

    // Into the picture of all VRAM with it
    void land(Stage &s)
    {
        submit();
        settle(s);
        s.live = false;
        landings++, steady = 0;
        from_stage(s);
    }
    void land_at(const Box &b)
    {
        for (Stage &s : stages)
            if (s.live && s.area.meets(b))
                land(s);
    }

    // Binds the target of a batch and clears it if it is fresh. The places in it are those in VRAM: the view begins outside of it.
    // If it has depths the test is on after this, for solid ones, and leave_stage() has to come when all is drawn.
    void to_stage(Stage &s)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, s.draws ? s.draws : s.fbo);
        glViewport(-s.area.x0 * scale, -s.area.y0 * scale, VRAM_W * scale, VRAM_H * scale);
        glDisable(GL_SCISSOR_TEST);
        if (s.fresh)
            glClearColor(s.colour[0], s.colour[1], s.colour[2], s.colour[3]);
        if (s.depth)
            Depth::begin(s.fresh, s.fresh || layers.empty() || !layers[0].resumes);
        else if (s.fresh)
            gles_clears(GL_COLOR_BUFFER_BIT);
        s.fresh = false, s.half = {0, 0, 0, 0};
    }
    void leave_stage(const Stage &s)
    {
        if (!s.depth)
            return;
        glDisable(GL_DEPTH_TEST);
        if (!halfway)
            hidden.leave();
    }
    // For what is filled and nothing is drawn in
    void settle(Stage &s)
    {
        if (!s.live || !s.fresh)
            return;
        plain();
        to_stage(s);
        leave_stage(s);
    }

    // The target for something in this area, -1 for the picture of all VRAM
    int stage_of(const Box &b)
    {
        for (int i = 0; i < 2; i++)
            if (stages[i].live && holds(stages[i].area, b))
                return i;
        land_at(b);
        return -1;
    }

    // The parts of VRAM that were shown last, two different ones: the game's two pictures.
    Box screens[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
    static bool same(const Box &a, const Box &b) { return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1; }
    void see_screen(const Box &b)
    {
        if (same(screens[0], b))
            return;
        screens[1] = screens[0];
        screens[0] = b;
    }

    // The live target for a screen, made if there is none; nullptr if it cannot be.
    Stage *stage_for(const Box &b)
    {
        Stage &s = same(stages[0].area, b) ? stages[0] : same(stages[1].area, b) ? stages[1] : !stages[0].live ? stages[0] : stages[1];
        if (s.live && same(s.area, b))
            return &s;
        land_at(b);
        if (s.live)
            land(s);
        submit();
        if (!same(s.area, b)) {
            drop(s, true);
            const int w = b.x1 - b.x0, h = b.y1 - b.y0;
            glActiveTexture(GL_TEXTURE0);
            s.texture = stage_texture(w * scale, h * scale);
            s.fbo = gles_framebuffer(s.texture);
            if (s.fbo && smooth_fbo)
                s.draws = several.framebuffer(s.texture);
            else if (s.fbo && hidden.on)
                s.draws = gles_framebuffer(s.texture);
            if (s.draws && hidden.on) {
                glBindFramebuffer(GL_FRAMEBUFFER, s.draws);
                s.depth = hidden.attach(w * scale, h * scale, smooth_fbo ? several.samples : 0);
                if (!gl_ok("making the depths of a picture") || !s.depth) {     // then all is painted, as it was
                    port_log("gpu_gles: what is hidden is drawn all the same: no buffer for the depths");
                    glDeleteFramebuffers(1, &s.draws);
                    glDeleteRenderbuffers(1, &s.depth);
                    s.depth = 0, hidden.on = false;
                    s.draws = smooth_fbo ? several.framebuffer(s.texture) : 0;
                }
            }
            if (!gl_ok("making a target for a picture") || !s.fbo || (smooth_fbo && !s.draws)) {
                drop(s, true);
                no_stages = true;
                return nullptr;
            }
            s.area = b;
        }
        return &s;
    }

    // An area gets one colour, in parts of 31 (more exact with full colour): so a picture begins, or with two players the half of one. True if that
    // is all done here; false: it is still to be drawn.
    bool begin_picture(const Box &b, float red, float green, float blue, bool bit15)
    {
        if (no_stages || landings >= MOST_LANDINGS || (b.y1 - b.y0) < 100)
            return false;
        const Box *screen = nullptr;
        for (const Box &one : screens)
            if (!one.empty() && holds(one, b) && b.x0 == one.x0 && b.x1 == one.x1)
                screen = &one;
        if (!screen || screen->x0 % 16 || screen->x1 % 16)
            return false;
        const bool whole = same(*screen, b);
        Stage *s = nullptr;
        for (Stage &one : stages)
            if (one.live && same(one.area, *screen))
                s = &one;
        if (!whole && s) {
            // Both halves are filled before anything of them is drawn: nothing stays of what was there, so the chip need not fetch it either.
            if (!s->half.empty() && !s->half.meets(b) && b.y1 - b.y0 + s->half.y1 - s->half.y0 == screen->y1 - screen->y0)
                s->fresh = true, s->colour[0] = red * step, s->colour[1] = green * step, s->colour[2] = blue * step, s->colour[3] = bit15;
            s->half = b;
            return false;
        }
        if (!whole)
            into_picture(*screen);
        if (!s)
            s = stage_for(*screen);
        if (!s)
            return false;
        const Box &area = s->area;
        submit();
        draws_in(area);
        whole_drawn(area);
        s->live = true;
        s->fresh = whole, s->half = {0, 0, 0, 0};
        if (whole) {
            s->colour[0] = red * step, s->colour[1] = green * step, s->colour[2] = blue * step, s->colour[3] = bit15;
            return true;
        }
        to_stage_from_picture(*s);
        return false;
    }

    // present() has shown a picture
    void shown_one()
    {
        if (++steady >= STEADY)
            landings = steady = 0;
        since_full++;
        gpu_gles_times.filled = readies ? int(std::max(ready_count * 4000 / (MOST_READY * 3), size_t(shelves_end) * 1000 / size_t(ready_size))) : 0;
        // Full it would be in the middle of a picture, and what is drawn after that would not know what is nearer already. So it is emptied here, when it is
        // nearly so. Not soon after the last time, though: then the pictures need as much.
        const bool nearly = ready_count > MOST_READY * 5 / 8 || shelves_end > ready_size * 3 / 4;
        if (readies && more_ready && nearly && (since_full > 60 || (ready_size < READY_LARGE && !no_larger)))
            empty_ready();
        more_ready = false;
    }

    // The texture window: along each axis the texel's number is as it is but for its upper bits.
    struct Axis {
        int size, mask, offset;         // the first is how far it goes till those bits change
        Axis(int m, int o) : size(m ? (m & -m) * 8 : 256), mask(m * 8), offset((o & m) * 8) {}
        int start(int part) const { return ((part * size) & 255 & ~mask) | offset; }        // the texel that the part's first one is
        bool one() const { return ((mask + size) & 255) == 0; }     // all parts have the same texels
    };

    // Where in VRAM the texels u0..u1 x v0..v1, inclusive, are: f(Box)
    template <class F> static void places_of(const GpuStyle &s, const Axis &u, const Axis &v, int u0, int v0, int u1, int v1, F f)
    {
        if (u.mask)
            u0 = u.one() ? u.offset : 0, u1 = u.one() ? u.offset + u.size - 1 : 255;
        if (v.mask)
            v0 = v.one() ? v.offset : 0, v1 = v.one() ? v.offset + v.size - 1 : 255;
        const int shift = s.depth == 0 ? 2 : s.depth == 1 ? 1 : 0;
        wrapped(s.page_x + (u0 >> shift), s.page_y + v0, (u1 >> shift) - (u0 >> shift) + 1, v1 - v0 + 1,
                [&](int px, int py, int pw, int ph, int, int) { f(Box{px, py, px + pw, py + ph}); });
    }
    std::vector<uint8_t> bytes;

    // A picture of a movie, 3 bytes a pixel, from vram into the bound texture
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

    // ---- smooth textures made ready ------------------------------------------------
    // The part of a texture page that polygons have shown so far with one CLUT and one texture window, in colours. All that lies on a page with other
    // CLUTs is there, too, as nonsense, but no polygon looks at it: the places at its corners are the middles of its own outermost texels, so the
    // filter never goes beyond them. A texel that is not drawn is 0 in all four parts, any other has 255 in the last. Where some have bit 15 and some
    // have not, those that have are there once more to the right, and a pixel takes a second look.
    struct Ready {
        uint64_t key = 0;               // never 0 for a used one
        uint64_t of = 0;                // what is there, as a number
        uint32_t news = 0, versions = 0;        // when it was last looked at, and the sum of `version` of its lines then
        uint32_t blocks = 0;            // where it lies, and its CLUT
        int u0 = 0, v0 = 0, u1 = -1, v1 = -1;   // inclusive, before the window
        int x = 0, y = 0;               // the place of u0 v0
        bool partly = false;            // vram has not the newest of all of it: whoever wants a part has to ask for that first
        bool some15 = false, all15 = false;     // some of the texels that are drawn have bit 15 and some not; all have it
    };
    static constexpr size_t MOST_READY = 2048;     // a power of 2
    static constexpr int READY_STEP = 16;          // the parts begin and end at multiples of this, not to grow by a little each time
    std::vector<Ready> ready;           // by the key; the next free one if that is taken
    size_t ready_count = 0, ready_last = 0;
    bool more_ready = false;            // there is something new since the last picture
    struct Shelf { int y, h, x; };
    std::vector<Shelf> shelves;
    int shelves_end = 0;
    std::vector<uint32_t> pixels;
    std::vector<uint8_t> with15;

    // Whether what is remembered of the polygon still holds: nothing that make_ready() and all_drawn() look at has changed.
    bool remembers() const { return memory.place && memory.place->there && memory.place->news == news && memory.place->moves == moves && readies; }
    // now: as it was found out just now
    void remember(const GpuMemo &now)
    {
        if (!memory.place)
            return;
        if (memory.check && remembers()) {
            const GpuMemo &was = *memory.place;
            memory.checked++;
            if (was.semi != now.semi || was.solid != now.solid || memcmp(was.model, now.model, sizeof now.model))
                mistaken("something else");
        }
        GpuMemo &to = *memory.place;
        to.there = now.there, to.semi = now.semi, to.solid = now.solid, to.news = now.news, to.moves = now.moves;
        memcpy(to.model, now.model, sizeof to.model);       // where its corners are has not changed
    }
    // The same when nothing is to be compared
    void remember_now(const void *model, size_t bytes, bool semi, bool solid)
    {
        GpuMemo &to = *memory.place;
        to.there = true, to.semi = semi, to.solid = solid, to.news = news, to.moves = moves;
        memcpy(to.model, model, bytes);
        memset(to.model + bytes, 0, sizeof to.model - bytes);
    }
    void mistaken(const char *what) override
    {
        if (memory.wrong++ < 5)
            port_log("gpu_gles: a polygon is not as it was remembered: %s", what);
    }
    // The places that a polygon was moved to by hand and all at once may differ by what the chip cannot tell. first: the number of its first corner
    void compare_places(const GpuVertex *v, int count, int first)
    {
        for (int i = 0; i < count; i++) {
            const Exact &e = v[i].exact;
            const float x = memory.expect->x[first + i], y = memory.expect->y[first + i], z = memory.expect->z[first + i];
            const float far = std::max(std::fabs(e.x), std::fabs(e.y));
            if (!(std::fabs(e.x - x) <= 0.001f + far * 1e-6f) || !(std::fabs(e.y - y) <= 0.001f + far * 1e-6f) || !(std::fabs(e.z - z) <= e.z * 1e-5f))
                return mistaken("its place");
        }
    }

    // What was found out about the texture of a polygon whose texture is ready: many of a picture show the same piece of it in the same way.
    struct Found {
        uint64_t key = 0;       // look_key(), 0: none
        uint32_t part = 0, news = 0, moves = 0;
        uint16_t style = 0;     // what else the model depends on
        bool semi = false, solid = false;
        alignas(4) uint8_t model[sizeof GpuMemo::model] = {};       // as there
    };
    static constexpr size_t FOUND = 1024;       // a power of 2
    std::vector<Found> found = std::vector<Found>(FOUND);
    struct Sought {
        uint64_t key;           // 0: it is not to be looked for, and not to be put there
        uint32_t part;
        uint16_t style;
        Found *at;
    };
    Sought sought(const GpuStyle &s, const GpuTexels &t)
    {
        if (!s.textured || !readies || memory.check || s.flat || s.set_mask || s.check_mask || ((t.u0 | t.v0 | t.u1 | t.v1) & ~255))
            return {0, 0, 0, nullptr};
        const uint64_t key = look_key(s);
        const uint32_t part = uint32_t(t.u0) | uint32_t(t.v0) << 8 | uint32_t(t.u1) << 16 | uint32_t(t.v1) << 24;
        gpu_gles_times.looked++;
        return {key, part, uint16_t(s.raw_texture | s.semi << 1 | s.dither << 2 | s.sharp << 3 | s.holes << 4 | s.blend << 5),
                &found[size_t(((key ^ key >> 31) * 0x9E3779B97F4A7C15ull ^ uint64_t(part) * 0xD6E8FEB86659FD93ull) >> 48) & (FOUND - 1)]};
    }
    const Found *find(const Sought &w) const
    {
        const bool there = w.key && w.at->key == w.key && w.at->part == w.part && w.at->news == news && w.at->moves == moves && w.at->style == w.style;
        gpu_gles_times.found += there;
        return there ? w.at : nullptr;
    }
    void found_out(const Sought &w, const void *model, size_t bytes, bool semi, bool solid)
    {
        if (!w.key)
            return;
        Found &f = *w.at;
        f.key = w.key, f.part = w.part, f.news = news, f.moves = moves, f.style = w.style, f.semi = semi, f.solid = solid;
        memcpy(f.model, model, bytes);
    }

    void forget_ready()
    {
        moves++;
        ready.assign(readies ? MOST_READY : 0, Ready());
        ready_count = ready_last = 0;
        shelves.clear();
        shelves_end = 0;
    }

    // It is full: all anew, in a larger one if that was so not long ago. Nothing may wait to be drawn.
    void empty_ready()
    {
        gpu_gles_times.emptied++;
        if (since_full < SOON && ready_size < READY_LARGE && !no_larger) {
            make_readies(READY_LARGE);
            no_larger = !readies;
            if (no_larger)              // for the small one there was
                make_readies(READY_SMALL);
        }
        since_full = 0;
        if (readies)
            forget_ready();
    }

    bool shelve(int w, int h, int &x, int &y)
    {
        Shelf *best = nullptr;
        for (Shelf &s : shelves)
            if (s.h >= h && s.h <= h + h / 2 && s.x + w <= ready_size && (!best || s.h < best->h))
                best = &s;
        if (!best) {
            if (shelves_end + h > ready_size)
                return false;
            shelves.push_back({shelves_end, h, 0});
            shelves_end += h;
            best = &shelves.back();
        }
        x = best->x, y = best->y;
        best->x += w;
        return true;
    }

    // Where the key is, or the free one for it
    size_t ready_place(uint64_t key) const
    {
        uint64_t h = (key ^ key >> 32) * 0x9E3779B97F4A7C15ull;
        size_t at = size_t(h >> 40) & (MOST_READY - 1);
        while (ready[at].key && ready[at].key != key)
            at = (at + 1) & (MOST_READY - 1);
        return at;
    }

    // Has the texels of t. nullptr: it has to be drawn from the texture as it is in VRAM.
    const Ready *make_ready(const GpuStyle &s, const GpuTexels &t)
    {
        if (s.flat)
            return nullptr;             // its corners are half a texel beyond those middles
        if (t.u1 > 255 || t.v1 > 255 || t.u0 < 0 || t.v0 < 0)
            return nullptr;
        const bool direct15 = s.depth == 2;
        const uint64_t key = look_key(s);
        const auto has = [&](const Ready &r) { return r.key == key && r.u0 <= t.u0 && r.v0 <= t.v0 && r.u1 >= t.u1 && r.v1 >= t.v1; };
        if (ready[ready_last].key != key)
            ready_last = ready_place(key);
        if (Ready &r = ready[ready_last]; has(r) && !r.partly && (r.news == news || !is_new(r.blocks, r.news))) {
            r.news = news;
            return &r;
        }

        Ready r = ready[ready_last];
        const bool grows = !has(r);
        if (r.key != key)
            r = Ready(), r.key = key, r.u0 = t.u0, r.v0 = t.v0, r.u1 = t.u1, r.v1 = t.v1;
        if (grows) {
            r.u0 = std::min(r.u0, t.u0) & ~(READY_STEP - 1), r.v0 = std::min(r.v0, t.v0) & ~(READY_STEP - 1);
            r.u1 = std::max(r.u1, t.u1) | (READY_STEP - 1), r.v1 = std::max(r.v1, t.v1) | (READY_STEP - 1);
        }
        const Axis u(s.window_mask_x, s.window_x), v(s.window_mask_y, s.window_y);
        const int colours = direct15 ? 0 : s.depth ? 256 : 16, clut_y = s.clut_y & (VRAM_H - 1);
        // only what this polygon shows has to be there: what is beside it may be part of a picture
        bool there = true;
        places_of(s, u, v, t.u0, t.v0, t.u1, t.v1, [&](const Box &b) { there = there && fetch(b, true); });
        if (colours)
            wrapped(s.clut_x, clut_y, colours, 1, [&](int px, int py, int pw, int ph, int, int) { there = there && fetch({px, py, px + pw, py + ph}, false); });
        if (!there)
            return nullptr;
        r.versions = colours ? version[clut_y] : 0;
        r.partly = false;
        r.blocks = 0;
        if (colours)
            wrapped(s.clut_x, clut_y, colours, 1, [&](int px, int py, int pw, int ph, int, int) { r.blocks |= blocks_of({px, py, px + pw, py + ph}); });
        places_of(s, u, v, r.u0, r.v0, r.u1, r.v1, [&](const Box &b) {
            r.partly = r.partly || drawn.any(b);
            r.blocks |= blocks_of(b);
            for (int y = b.y0; y < b.y1; y++)
                r.versions += version[y];
        });
        r.news = news;
        if (!grows && r.versions == ready[ready_last].versions) {
            ready[ready_last].news = news, ready[ready_last].partly = r.partly, ready[ready_last].blocks = r.blocks;
            return &ready[ready_last];
        }

        const int w = r.u1 - r.u0 + 1, h = r.v1 - r.v0 + 1;
        enum : uint8_t { NOTHING = 0, WITHOUT = 1, WITH = 2 };
        uint32_t table[256];
        uint8_t kinds[256];
        const auto look = [](uint16_t word, uint32_t &to, uint8_t &kind) {
            const uint8_t part[4] = {uint8_t((word & 31) << 3), uint8_t((word >> 5 & 31) << 3), uint8_t((word >> 10 & 31) << 3), uint8_t(word ? 255 : 0)};
            memcpy(&to, part, 4);
            kind = !word ? NOTHING : word & 0x8000 ? WITH : WITHOUT;
        };
        for (int i = 0; i < colours; i++)
            look(vram[size_t(clut_y) * VRAM_W + ((s.clut_x + i) & (VRAM_W - 1))], table[i], kinds[i]);
        pixels.resize(size_t(w) * h * 2);
        with15.resize(size_t(w));
        uint8_t all = 0;
        uint64_t of = 1;
        for (int j = r.v0; j <= r.v1; j++) {
            const uint16_t *line = &vram[size_t((s.page_y + v.start(j / v.size) + j % v.size) & (VRAM_H - 1)) * VRAM_W];
            uint32_t *to = &pixels[size_t(j - r.v0) * w * 2];
            for (int i = 0; i < w; i++) {
                const int x = u.start((r.u0 + i) / u.size) + (r.u0 + i) % u.size;
                uint8_t kind;
                if (direct15) {
                    look(line[(s.page_x + x) & (VRAM_W - 1)], to[i], kind);
                } else {
                    const int index = s.depth ? line[(s.page_x + x / 2) & (VRAM_W - 1)] >> (x % 2 * 8) & 255 : line[(s.page_x + x / 4) & (VRAM_W - 1)] >> (x % 4 * 4) & 15;
                    to[i] = table[index], kind = kinds[index];
                }
                all |= kind;
                to[w + i] = kind == WITH ? to[i] : 0;
                of = (of ^ to[i] ^ uint64_t(kind) << 32) * 0x9E3779B97F4A7C15ull;
                of ^= of >> 29;
            }
        }
        r.some15 = all == (WITHOUT | WITH), r.all15 = all == WITH;
        const bool same = !grows && of == r.of;         // something else on these lines is new
        r.of = of;
        if (!same) {
            moves += ready[ready_last].key != 0;        // nobody has been told of a new one
            const int wide = r.some15 ? w * 2 : w;
            more_ready = true;
            if (ready_count >= MOST_READY * 3 / 4 || !shelve(wide, h, r.x, r.y)) {
                submit();
                empty_ready();
                if (!readies)
                    return nullptr;
                shelve(wide, h, r.x, r.y);
            }
            if (!r.some15)
                for (int row = 1; row < h; row++)       // close up
                    memmove(&pixels[size_t(row) * w], &pixels[size_t(row) * w * 2], size_t(w) * 4);
            // A new place each time: nothing that waits to be drawn, or is being drawn, looks at it.
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, readies);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, wide, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        }
        ready_last = ready_place(key);
        ready_count += !ready[ready_last].key;
        ready[ready_last] = r;
        return &ready[ready_last];
    }

    // ---- what is solid ----------------------------------------------------------------
    // Whether all of the texels of t are drawn, with this CLUT and this window, and whether none has bit 15. Remembered: the same pieces of the same
    // textures come picture after picture. vram has to have them; if it has not, the answer is no.
    struct Answer {
        uint64_t key = 0;
        uint32_t part = 0, news = 0, versions = 0, blocks = 0;
        bool all = false, none15 = false;
    };
    // By what the finds are found: the texture with its CLUT and window, the part of it, and a number of both
    struct Piece {
        uint64_t key, number;
        uint32_t part;
        Piece(const GpuStyle &s, const GpuTexels &t) : Piece(look_key(s), t.u0, t.v0, t.u1, t.v1) {}
        Piece(uint64_t k, int u0, int v0, int u1, int v1) : key(k), part(uint32_t(u0) | uint32_t(v0) << 8 | uint32_t(u1) << 16 | uint32_t(v1) << 24)
        {
            number = (key ^ key >> 31) * 0x9E3779B97F4A7C15ull ^ uint64_t(part) * 0xD6E8FEB86659FD93ull;
        }
    };
    bool all_drawn(const GpuStyle &s, const GpuTexels &t) { return answer(s, t, Piece(s, t)).all; }
    bool all_drawn(const GpuStyle &s, const GpuTexels &t, const Piece &k) { return answer(s, t, k).all; }
    bool without15(const GpuStyle &s, const GpuTexels &t) { return answer(s, t, Piece(s, t)).none15; }       // nothing is seen through it, whatever its command says
    bool without15(const GpuStyle &s, const GpuTexels &t, const Piece &k) { return answer(s, t, k).none15; }
    static constexpr size_t ANSWERS = 4096;
    std::vector<Answer> answers = std::vector<Answer>(ANSWERS);
    static uint64_t look_key(const GpuStyle &s)         // never 0
    {
        return 1ull << 63 | uint64_t(s.window_mask_x) | uint64_t(s.window_mask_y) << 5 | uint64_t(s.window_x) << 10 | uint64_t(s.window_y) << 15 |
               uint64_t(s.depth) << 20 | uint64_t(s.page_x / 64) << 22 | uint64_t(s.page_y / 256) << 26 |
               (s.depth == 2 ? 0 : uint64_t(s.clut_x / 16) << 27 | uint64_t(s.clut_y) << 33);
    }
    const Answer &answer(const GpuStyle &s, const GpuTexels &t, const Piece &k)
    {
        static const Answer NO;
        if (((t.u0 | t.v0 | t.u1 | t.v1) & ~255) || s.depth == 2)
            return NO;
        const uint64_t key = k.key;
        const uint32_t part = k.part;
        Answer &a = answers[size_t(k.number >> 52) & (ANSWERS - 1)];
        const bool mine = a.key == key && a.part == part;
        if (mine && (a.news == news || !is_new(a.blocks, a.news))) {
            a.news = news;
            return a;
        }
        const Axis u(s.window_mask_x, s.window_x), v(s.window_mask_y, s.window_y);
        const int colours = s.depth ? 256 : 16, clut_y = s.clut_y & (VRAM_H - 1);
        uint32_t versions = version[clut_y], blocks = 0;
        bool here = true;
        const auto look = [&](const Box &b) {
            here = here && !drawn.any(b);
            blocks |= blocks_of(b);
            for (int y = b.y0; y < b.y1; y++)
                versions += version[y];
        };
        places_of(s, u, v, t.u0, t.v0, t.u1, t.v1, look);
        wrapped(s.clut_x, clut_y, colours, 1, [&](int px, int py, int pw, int ph, int, int) {
            here = here && !drawn.any({px, py, px + pw, py + ph}), blocks |= blocks_of({px, py, px + pw, py + ph});
        });
        if (!here)
            return NO;
        if (!mine || a.versions != versions) {
            uint8_t kinds[256], some = 0, seen = 0;     // 1: not drawn, 2: with bit 15; what the CLUT has, and what of it was seen
            for (int i = 0; i < colours; i++) {
                const uint16_t word = vram[size_t(clut_y) * VRAM_W + ((s.clut_x + i) & (VRAM_W - 1))];
                some |= kinds[i] = !word ? 1 : word & 0x8000 ? 2 : 0;
            }
            for (int j = t.v0; seen != some && j <= t.v1; j++) {
                const uint16_t *line = &vram[size_t((s.page_y + v.start(j / v.size) + j % v.size) & (VRAM_H - 1)) * VRAM_W];
                for (int i = t.u0; i <= t.u1; i++) {
                    const int x = u.start(i / u.size) + i % u.size;
                    seen |= kinds[s.depth ? line[(s.page_x + x / 2) & (VRAM_W - 1)] >> (x % 2 * 8) & 255 : line[(s.page_x + x / 4) & (VRAM_W - 1)] >> (x % 4 * 4) & 15];
                }
            }
            a = {key, part, news, versions, blocks, !(seen & 1), !(seen & 2)};
        }
        a.news = news;
        return a;
    }

    // Nothing of a triangle of exact points with this box, in pixels of the picture, is to be seen: it lies between the middles of the pixels. Not
    // to be asked with several samples a pixel. The chip may move the corners by up to a 16th.
    static bool between_pixels(float x0, float y0, float x1, float y1)
    {
        constexpr float BESIDE = 1.0f / 8;
        return floorf(x0 - BESIDE - 0.5f) == floorf(x1 + BESIDE - 0.5f) || floorf(y0 - BESIDE - 0.5f) == floorf(y1 + BESIDE - 0.5f);
    }

    // In place of the one there is, if there is one
    void make_readies(int size)
    {
        moves++;
        glDeleteTextures(1, &readies);
        ready_size = size;
        glActiveTexture(GL_TEXTURE0);
        glGenTextures(1, &readies);
        glBindTexture(GL_TEXTURE_2D, readies);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (!gl_ok("making the texture for smooth ones")) {     // the shader mixes them itself then
            glDeleteTextures(1, &readies);
            readies = 0;
        }
    }

    // For create(), when it is known whether there are smooth edges
    void find_hidden()
    {
        hidden = Depth();
        if (!g_skip_hidden && !g_true_depth)
            return;
        const Multisample &how = smooth_fbo ? several : Multisample();
        hidden = Depth::find(how);
        plain();
        hidden.on = hidden.on && hidden.works(how);
        const char *const name[] = {"a_pos", nullptr};
        if (hidden.on && g_true_depth) {
            cover_program = gles_program(with_back(COVER_VS).c_str(), COVER_FS, "cover", name);
            hidden.on = cover_program;
            glUseProgram(cover_program);
            cover_squeeze = glGetUniformLocation(cover_program, "u_squeeze");
            glUniform1f(glGetUniformLocation(cover_program, "u_back"), hidden.front());
            glUniform2f(glGetUniformLocation(cover_program, "u_size"), float(VRAM_W * scale), float(VRAM_H * scale));
        }
        port_log("gpu_gles: what is hidden is %s", hidden.on ? g_true_depth ? "left out by its true depth" : "left out" : "drawn all the same: the chip's depths do not work");
    }
    // For create(): nothing is anywhere yet
    void start_anew()
    {
        std::fill(vram.begin(), vram.end(), uint16_t(0));
        drawn = Cells();
        written({0, 0, VRAM_W, VRAM_H});
        no_stages = false;
        number = 0;
        layers.clear();
        answers.assign(ANSWERS, Answer());
        forget_ready();
    }
    // For destroy()
    void drop_all(bool context_alive)
    {
        if (context_alive) {
            glDeleteTextures(1, &readies);
            glDeleteProgram(cover_program);
        }
        gles_clears.destroy(context_alive);
        cover_program = 0;
        readies = 0, since_full = SOON, no_larger = false;
        for (Stage &s : stages)
            drop(s, context_alive);
    }
};
