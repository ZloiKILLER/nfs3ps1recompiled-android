#include "gte.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

int gte_width = 4096;

namespace {
typedef int16_t s16;
typedef uint8_t u8;
typedef uint16_t u16;
typedef int32_t s32;
typedef uint32_t u32;
typedef int64_t s64;

// data registers
enum { VXY0 = 0, VZ0 = 1, RGBC = 6, OTZ = 7, IR0 = 8, SXY0 = 12, SXY1 = 13, SXY2 = 14, SXYP = 15, SZ0 = 16, SZ1 = 17, SZ2 = 18, SZ3 = 19,
       RGB0 = 20, RGB1 = 21, RGB2 = 22, MAC0 = 24, IRGB = 28, ORGB = 29, LZCS = 30, LZCR = 31 };
// control registers: three matrices with a vector behind each, 8 apart, then the projection
enum { TR = 5, BK = 13, FC = 21, OFX = 24, OFY = 25, H = 26, DQA = 27, DQB = 28, ZSF3 = 29, ZSF4 = 30, FLAG = 31 };

enum : u32 { F_IR0 = 1u << 12, F_SY2 = 1u << 13, F_SX2 = 1u << 14, F_MAC0_NEG = 1u << 15, F_MAC0_POS = 1u << 16, F_DIVIDE = 1u << 17,
             F_SZ3 = 1u << 18, F_COLOUR_B = 1u << 19, F_IR3 = 1u << 22, F_MAC3_NEG = 1u << 25, F_MAC3_POS = 1u << 28,
             F_ERROR = 1u << 31, F_ERRORS = 0x7F87E000 };

inline s32 lo16(u32 v) { return (s16)v; }
inline s32 hi16(u32 v) { return (s16)(v >> 16); }

struct Reciprocal {
    u8 at[257];
    constexpr Reciprocal() : at()
    {
        for (int i = 0; i < 257; i++) {
            int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
            at[i] = (u8)(v < 0 ? 0 : v);
        }
    }
};
constexpr Reciprocal reciprocal;

struct Matrix { s32 m[3][3]; };
struct Vector { s32 v[3]; };

// ---- what the words in the matrix were cut from, see gte.h ---------------------
template <int WORDS, int VALUES> struct Known {
    static constexpr int COUNT = 64;
    struct Entry { u32 cut[WORDS]; float fine[VALUES]; } at[COUNT];
    int used = 0, next = 0;
    const float *find(const u32 *cut) const                 // the latest first
    {
        for (int i = 1; i <= used; i++) {
            const Entry &e = at[(next + COUNT - i) % COUNT];
            if (e.cut[0] == cut[0] && !memcmp(e.cut, cut, sizeof e.cut))
                return e.fine;
        }
        return nullptr;
    }
    void add(const u32 *cut, const float *fine)
    {
        Entry &e = at[next];
        memcpy(e.cut, cut, sizeof e.cut), memcpy(e.fine, fine, sizeof e.fine);
        next = (next + 1) % COUNT;
        used += used < COUNT;
    }
};
Known<5, 9> turns;
Known<3, 4> moves;                                          // the fourth: how many of its units 1/64 m has

struct FineVertex { s16 x, y, z; u16 round; float place[3], units; };
FineVertex vertices[2048][2];                               // two with the same number: the later one first
u16 vertices_round = 1;
FineVertex *vertex_slot(s32 x, s32 y, s32 z) { return vertices[((u32)x * 73856093u ^ (u32)y * 19349663u ^ (u32)z * 83492791u) >> 7 & 2047]; }
bool is_vertex(const FineVertex &f, s32 x, s32 y, s32 z) { return f.round == vertices_round && f.x == x && f.y == y && f.z == z; }

// What is loaded now, looked up when it is first needed after a change
const float *loaded_turn, *loaded_move;
float loaded_flip;                                          // 1 or -1: nothing but the screen's y the other way round, or not even that
void look_up(const Gte &g)
{
    gte_stale = false;
    const u32 *c = g.c;
    const bool plain = c[0] == 0x1000 && !c[1] && ((u16)c[2] == 0x1000 || (u16)c[2] == 0xF000) && !(c[2] >> 16) && !c[3] && c[4] == 0x1000;
    loaded_flip = plain && !c[5] && !c[6] && !c[7] ? ((u16)c[2] == 0x1000 ? 1.0f : -1.0f) : 0.0f;
    loaded_turn = turns.find(c);
    loaded_move = loaded_turn ? moves.find(c + 5) : nullptr;
}
}

void gte_fine_turn(const u32 cut[5], const float matrix[9]) { turns.add(cut, matrix), gte_stale = true; }
void gte_fine_move(const u32 cut[3], const float move[3], float units)
{
    const float all[4] = {move[0], move[1], move[2], units};
    moves.add(cut, all), gte_stale = true;
}
void gte_fine_vertex(int x, int y, int z, const float place[3], float units)
{
    FineVertex *slot = vertex_slot((s16)x, (s16)y, (s16)z);
    if (!is_vertex(slot[0], (s16)x, (s16)y, (s16)z))
        slot[1] = slot[0];
    slot[0] = {(s16)x, (s16)y, (s16)z, vertices_round, {place[0], place[1], place[2]}, units};
}
void gte_fine_forget() { vertices_round = (u16)(vertices_round % 0xFFFF + 1); }
bool gte_fine_now(const Gte &g, float matrix[9])
{
    if (gte_stale)
        look_up(g);
    if (loaded_turn)
        memcpy(matrix, loaded_turn, 9 * sizeof(float));
    return loaded_turn;
}

namespace {
// Inlined whatever the compiler thinks: else the functions of single commands end up as calls of one that looks at the command again. And a Unit
// whose address goes nowhere stays in registers, FLAG with it: what is worth a call is static and gets the Gte.
#define ALWAYS __attribute__((always_inline))

// shift: 12 or 0; lm: IR1-3 stop at 0 rather than at -8000h
template <int shift, bool lm> struct Unit {
    Gte &g;
    u32 flag = 0;

    explicit Unit(Gte &gte) : g(gte) {}

    s32 ir(int i) const { return lo16(g.d[IR0 + i]); }
    s32 mac(int i) const { return (s32)g.d[MAC0 + i]; }
    s32 control(int reg) const { return (s32)g.c[reg]; }

    ALWAYS s32 clamp(s64 v, s32 low, s32 high, u32 bit)
    {
        // without a branch: which points are beside the screen cannot be foretold
        const s64 to = std::min<s64>(std::max<s64>(v, low), high);
        flag |= to != v ? bit : 0;
        return (s32)to;
    }

    // A step of a sum in accumulator i (1-3): it has 44 bits, and each addition is checked by itself.
    ALWAYS s64 step(int i, s64 v)
    {
        if (v > 0x7FFFFFFFFFF)
            flag |= F_MAC3_POS << (3 - i);
        else if (v < -0x80000000000)
            flag |= F_MAC3_NEG << (3 - i);
        return (s64)((uint64_t)v << 20) >> 20;
    }
    ALWAYS void set_mac(int i, s64 v) { g.d[MAC0 + i] = (u32)(step(i, v) >> shift); }
    ALWAYS s64 set_mac0(s64 v)
    {
        if (v > 0x7FFFFFFF)
            flag |= F_MAC0_POS;
        else if (v < -(s64)0x80000000)
            flag |= F_MAC0_NEG;
        g.d[MAC0] = (u32)v;
        return v;
    }
    ALWAYS void set_ir(int i, s32 v, bool from_zero) { g.d[IR0 + i] = (u32)clamp(v, from_zero ? 0 : -0x8000, 0x7FFF, F_IR3 << (3 - i)); }
    ALWAYS void irs_from_macs()
    {
        for (int i = 1; i <= 3; i++)
            set_ir(i, mac(i), lm);
    }

    ALWAYS void push_sz(s64 v)
    {
        g.d[SZ0] = g.d[SZ1], g.d[SZ1] = g.d[SZ2], g.d[SZ2] = g.d[SZ3];
        g.d[SZ3] = (u32)clamp(v, 0, 0xFFFF, F_SZ3);
    }
    ALWAYS void push_colour()
    {
        u32 v = g.d[RGBC] & 0xFF000000;
        for (int i = 0; i < 3; i++)
            v |= (u32)clamp(mac(i + 1) >> 4, 0, 0xFF, F_COLOUR_B << (2 - i)) << (i * 8);
        g.d[RGB0] = g.d[RGB1], g.d[RGB1] = g.d[RGB2], g.d[RGB2] = v;
    }

    ALWAYS Matrix matrix(int n) const
    {
        const u32 *r = g.c + n * 8;
        return {{{lo16(r[0]), hi16(r[0]), lo16(r[1])}, {hi16(r[1]), lo16(r[2]), hi16(r[2])}, {lo16(r[3]), hi16(r[3]), lo16(r[4])}}};
    }
    Vector vertex(int n) const { return {{lo16(g.d[n * 2]), hi16(g.d[n * 2]), lo16(g.d[n * 2 + 1])}}; }
    Vector irs() const { return {{ir(1), ir(2), ir(3)}}; }

    // One row of matrix * vector + translation * 1000h, before the shift.
    ALWAYS s64 row(int i, const s32 *m, const Vector &v, s32 translation)
    {
        if (__builtin_expect((u32)translation + 0x40000000 < 0x80000000, 1))       // the sum cannot leave the 44 bits
            return ((s64)translation << 12) + (s64)m[0] * v.v[0] + (s64)m[1] * v.v[1] + (s64)m[2] * v.v[2];
        s64 sum = step(i, ((s64)translation << 12) + (s64)m[0] * v.v[0]);
        sum = step(i, sum + (s64)m[1] * v.v[1]);
        return step(i, sum + (s64)m[2] * v.v[2]);
    }
    ALWAYS void transform(const Matrix &m, const Vector &v, int translation)
    {
        for (int i = 1; i <= 3; i++)
            g.d[MAC0 + i] = (u32)(row(i, m.m[i - 1], v, translation ? control(translation + i - 1) : 0) >> shift);
        irs_from_macs();
    }

    ALWAYS u32 divide()
    {
        u32 h = g.c[H] & 0xFFFF, z = g.d[SZ3];
        if (h >= z * 2) {
            flag |= F_DIVIDE;
            return 0x1FFFF;
        }
        return quotient(h, z);
    }
    ALWAYS static u32 quotient(u32 h, u32 z)
    {
        int n = __builtin_clz(z) - 16;
        u32 d = z << n;
        u32 u = reciprocal.at[(d - 0x7FC0) >> 7] + 0x101;
        d = (0x2000080 - d * u) >> 8;
        d = (0x80 + d * u) >> 8;
        u32 q = (u32)(((uint64_t)(h << n) * d + 0x8000) >> 16);
        return q > 0x1FFFF ? 0x1FFFF : q;
    }

    ALWAYS void project(const Matrix &m, int n, bool last)
    {
        const Vector v = vertex(n);
        s64 z = 0, sums[3];
        for (int i = 1; i <= 3; i++) {
            sums[i - 1] = z = row(i, m.m[i - 1], v, control(TR + i - 1));
            g.d[MAC0 + i] = (u32)(z >> shift);
        }
        // Nearly all points are before the camera and within the limits: then no flag can come but those of the screen.
        const s32 at_x = mac(1), at_y = mac(2), at_z = mac(3);
        const u32 h = g.c[H] & 0xFFFF;
        if (shift && !lm && __builtin_expect((u32)(at_x + 0x8000) <= 0xFFFF && (u32)(at_y + 0x8000) <= 0xFFFF && (u32)(at_z - 1) < 0x7FFF && z >> 12 == at_z && h < (u32)at_z * 2, 1)) {
            g.d[IR0 + 1] = (u32)at_x, g.d[IR0 + 2] = (u32)at_y, g.d[IR0 + 3] = (u32)at_z;
            g.d[SZ0] = g.d[SZ1], g.d[SZ1] = g.d[SZ2], g.d[SZ2] = g.d[SZ3], g.d[SZ3] = (u32)at_z;
            return on_screen(v, sums, quotient(h, (u32)at_z), at_x, at_y, last);
        }
        if (gte_beyond && shift && z >> 12 > 0 && (z >> 12 > 0xFFFF || std::abs(mac(1)) > 0x7FFF || std::abs(mac(2)) > 0x7FFF))
            return (void)(flag |= project_beyond(g, v, sums, last));
        set_ir(1, mac(1), lm);
        set_ir(2, mac(2), lm);
        // the third one's flag looks at the depth, the value at MAC3
        clamp(z >> 12, -0x8000, 0x7FFF, F_IR3);
        s32 low = lm ? 0 : -0x8000, z3 = mac(3);
        g.d[IR0 + 3] = (u32)(z3 < low ? low : z3 > 0x7FFF ? 0x7FFF : z3);
        push_sz(z >> 12);
        on_screen(v, sums, divide(), ir(1), ir(2), last);
    }
    ALWAYS void on_screen(const Vector &v, const s64 *sums, s64 q, s32 ir1, s32 ir2, bool last)
    {
        s64 x = set_mac0((q * ir1 * gte_width >> 12) + control(OFX)) >> 16;
        s64 y = set_mac0(q * ir2 + control(OFY)) >> 16;
        u32 sx = (u32)clamp(x, -0x400, 0x3FF, F_SX2), sy = (u32)clamp(y, -0x400, 0x3FF, F_SY2);
        g.d[SXY0] = g.d[SXY1], g.d[SXY1] = g.d[SXY2];
        g.d[SXY2] = (sx & 0xFFFF) | sy << 16;
        if (gte_points)
            push_exact(g, v, sums);
        if (last)
            g.d[IR0] = (u32)clamp(set_mac0(q * lo16(g.c[DQA]) + control(DQB)) >> 12, 0, 0x1000, F_IR0);
    }

    static __attribute__((noinline)) u32 project_beyond(Gte &g, const Vector &v, const s64 *sums, bool last)
    {
        Unit one(g);
        one.beyond(v, sums, last);
        return one.flag;
    }
    void beyond(const Vector &v, const s64 *sums, bool last)
    {
        for (int i = 1; i <= 3; i++)
            g.d[IR0 + i] = (u32)std::clamp(mac(i), -0x8000, 0x7FFF);
        g.d[SZ0] = g.d[SZ1], g.d[SZ1] = g.d[SZ2], g.d[SZ2] = g.d[SZ3];
        g.d[SZ3] = (u32)std::min<s64>(sums[2] >> 12, 0x3FFFF);
        const s64 q = std::min<s64>((s64)(g.c[H] & 0xFFFF) * 0x10000 / g.d[SZ3], 0x1FFFF);
        const auto seen = [&](s64 way) { return (s64)(g.c[H] & 0xFFFF) * way * 0x10000 / g.d[SZ3]; };       // by q it could be a pixel off
        const s64 x = ((seen(mac(1)) * gte_width >> 12) + control(OFX)) >> 16, y = (seen(mac(2)) + control(OFY)) >> 16;
        const u32 sx = (u32)clamp(x, -0x400, 0x3FF, F_SX2), sy = (u32)clamp(y, -0x400, 0x3FF, F_SY2);
        g.d[SXY0] = g.d[SXY1], g.d[SXY1] = g.d[SXY2];
        g.d[SXY2] = (sx & 0xFFFF) | sy << 16;
        if (gte_points)
            push_exact(g, v, sums);
        if (last)
            g.d[IR0] = (u32)std::clamp<s64>((q * lo16(g.c[DQA]) + control(DQB)) >> 12, 0, 0x1000);
    }

    // Before the camera, from the uncut matrix and place if they are known, and how many units 1/64 m has there. 0: they are not known.
    ALWAYS static float fine_place(const Gte &g, const Vector &v, float *to)
    {
        if (gte_stale)
            look_up(g);
        if (loaded_flip != 0) {
            const FineVertex *slot = vertex_slot(v.v[0], v.v[1], v.v[2]);
            const bool first = is_vertex(slot[0], v.v[0], v.v[1], v.v[2]);
            if (!first && !is_vertex(slot[1], v.v[0], v.v[1], v.v[2]))
                return 0;
            const FineVertex &known = slot[!first];
            to[0] = known.place[0], to[1] = known.place[1] * loaded_flip, to[2] = known.place[2];
            return known.units;
        }
        if (!loaded_turn)
            return 0;
        const float x = (float)v.v[0] + gte_rest[0], y = (float)v.v[1] + gte_rest[1], z = (float)v.v[2] + gte_rest[2];
        for (int i = 0; i < 3; i++)
            to[i] = loaded_turn[3 * i] * x + loaded_turn[3 * i + 1] * y + loaded_turn[3 * i + 2] * z +
                    (loaded_move ? loaded_move[i] : (float)(s32)g.c[TR + i]);
        return loaded_move ? loaded_move[3] : 1;
    }

    // The same without the unit's rounding and limits. Behind the camera z is negative: no point to draw, but one to work out others from.
    // Near the camera the game takes places in 1/256 m instead of 1/64: that looks the same, but the depth of all that is drawn has to be in one unit.
    static void push_exact(Gte &g, const Vector &v, const s64 *sums)
    {
        g.exact[0] = g.exact[1], g.exact[1] = g.exact[2];
        g.guessed[0] = g.guessed[1], g.guessed[1] = g.guessed[2];
        float at[3];
        const float units = gte_fine ? fine_place(g, v, at) : 0;
        g.guessed[2] = units == 0;
        if (units == 0)
            for (int i = 0; i < 3; i++)
                at[i] = (float)sums[i] / 4096.0f;
        else if (loaded_flip == 0 && at[2] > 0 && at[2] < 0x1FFF) {
            // the game takes a near place four times as large and projects it once more: 800B3C18
            const float larger[3] = {at[0] * 4, at[1] * 4, at[2] * 4};
            const s32 *mac = (const s32 *)(g.d + MAC0);
            gte_fine_vertex(mac[1] * 4, mac[2] * 4, mac[3] * 4, larger, units * 4);
        }
        if (at[2] == 0) {
            g.exact[2] = {0, 0, 0};
            return;
        }
        const float q = (float)(g.c[H] & 0xFFFF) / at[2];
        g.exact[2] = {at[0] * q * ((float)gte_width / 4096.0f) + (float)(s32)g.c[OFX] / 65536.0f, at[1] * q + (float)(s32)g.c[OFY] / 65536.0f, units == 0 ? at[2] : at[2] / units, 0, 0, gte_owner, gte_face};
    }

    ALWAYS void mvmva(u32 op)
    {
        int mx = op >> 17 & 3, vn = op >> 15 & 3, cv = op >> 13 & 3;
        Vector v = vn == 3 ? irs() : vertex(vn);
        Matrix m;
        if (mx < 3) {
            m = matrix(mx);
        } else {                                    // there is no fourth matrix: the unit takes what is on its wires
            s32 r = (s32)(g.d[RGBC] & 0xFF) << 4, a = lo16(g.c[1]), b = lo16(g.c[2]);
            m = {{{-r, r, ir(0)}, {a, a, a}, {b, b, b}}};
        }
        if (cv != 2) {
            transform(m, v, cv == 0 ? TR : cv == 1 ? BK : 0);
            float place[3];                         // the cars' points are turned first and projected later
            const float units = gte_fine && mx == 0 && cv == 0 && shift ? fine_place(g, v, place) : 0;
            if (units != 0)
                gte_fine_vertex(mac(1), mac(2), mac(3), place, units);
            return;
        }
        // With the far colour the unit loses the first part of the sum; it only shows in FLAG.
        for (int i = 1; i <= 3; i++) {
            const s32 *r = m.m[i - 1];
            s64 lost = step(i, ((s64)control(FC + i - 1) << 12) + (s64)r[0] * v.v[0]);
            clamp((s32)(lost >> shift), -0x8000, 0x7FFF, F_IR3 << (3 - i));
            s64 sum = step(i, (s64)r[1] * v.v[1]);
            g.d[MAC0 + i] = (u32)(step(i, sum + (s64)r[2] * v.v[2]) >> shift);
        }
        irs_from_macs();
    }

    // ---- colours -------------------------------------------------------------
    s32 colour(int i, u32 from) const { return (s32)(from >> (i * 8 - 8) & 0xFF); }

    // v[] is what the three accumulators hold; it goes towards the far colour by IR0
    ALWAYS void depth_cue(const s64 *v)
    {
        // v[] has 28 bits at the most. If the far colour has not many more, no sum can leave its bits.
        const auto small = [](s32 x) { return (u32)x + 0x40000000 < 0x80000000; };
        if (shift && __builtin_expect(small(control(FC)) && small(control(FC + 1)) && small(control(FC + 2)), 1)) {
            const s32 by = ir(0);
            u32 out = g.d[RGBC] & 0xFF000000;
            for (int i = 0; i < 3; i++) {
                const u32 bit = F_IR3 << (2 - i);
                const s32 way = clamp((s32)((((s64)control(FC + i) << 12) - v[i]) >> 12), -0x8000, 0x7FFF, bit);
                const s32 sum = (way * by + (s32)v[i]) >> 12;
                g.d[MAC0 + 1 + i] = (u32)sum;
                g.d[IR0 + 1 + i] = (u32)clamp(sum, lm ? 0 : -0x8000, 0x7FFF, bit);
                out |= (u32)clamp(sum >> 4, 0, 0xFF, F_COLOUR_B << (2 - i)) << (i * 8);
            }
            g.d[RGB0] = g.d[RGB1], g.d[RGB1] = g.d[RGB2], g.d[RGB2] = out;
            return;
        }
        for (int i = 1; i <= 3; i++) {
            s64 way = step(i, ((s64)control(FC + i - 1) << 12) - v[i - 1]) >> shift;
            set_ir(i, (s32)way, false);
        }
        for (int i = 1; i <= 3; i++)
            set_mac(i, (s64)ir(i) * ir(0) + v[i - 1]);
        irs_from_macs();
        push_colour();
    }
    ALWAYS void tint(s64 *v) const
    {
        for (int i = 1; i <= 3; i++)
            v[i - 1] = (s64)(colour(i, g.d[RGBC]) * ir(i)) << 4;
    }
    ALWAYS void tinted()
    {
        s64 v[3];
        tint(v);
        for (int i = 1; i <= 3; i++)
            set_mac(i, v[i - 1]);
        irs_from_macs();
        push_colour();
    }
    ALWAYS void tinted_cued()
    {
        s64 v[3];
        tint(v);
        depth_cue(v);
    }
    ALWAYS void cue_colour(u32 from)
    {
        s64 v[3];
        for (int i = 1; i <= 3; i++)
            v[i - 1] = (s64)colour(i, from) << 16;
        depth_cue(v);
    }
    ALWAYS void light(int n) { transform(matrix(1), vertex(n), 0); }
    ALWAYS void background() { transform(matrix(2), irs(), BK); }

    ALWAYS void run(u32 op)
    {
        switch (op & 0x3F) {
        case 0x01: project(matrix(0), 0, true); break;                                              // RTPS
        case 0x30: {                                                                                // RTPT
            const Matrix m = matrix(0);
            gte_face = 0;
            project(m, 0, false), project(m, 1, false), project(m, 2, true);
            break;
        }
        case 0x06: {                                                                                // NCLIP
            s64 x0 = lo16(g.d[SXY0]), y0 = hi16(g.d[SXY0]), x1 = lo16(g.d[SXY1]), y1 = hi16(g.d[SXY1]);
            s64 x2 = lo16(g.d[SXY2]), y2 = hi16(g.d[SXY2]);
            set_mac0(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1);
            Exact *const e = g.exact;
            if (gte_sides && e[0].z != 0 && e[1].z != 0 && e[2].z != 0) {
                double area = ((double)e[1].x - e[0].x) * ((double)e[2].y - e[0].y) - ((double)e[2].x - e[0].x) * ((double)e[1].y - e[0].y);
                if ((e[0].z < 0) != ((e[1].z < 0) != (e[2].z < 0)))         // seen through the camera, it is the other way round
                    area = -area;
                gte_face = area * gte_sides < 0 ? FACE_SIDED | FACE_AWAY : FACE_SIDED;
                e[0].spare = e[1].spare = e[2].spare = gte_face;
                g.d[MAC0] = 0;
            }
            break;
        }
        case 0x0C: {                                                                                // OP
            s64 d1 = lo16(g.c[0]), d2 = lo16(g.c[2]), d3 = lo16(g.c[4]), i1 = ir(1), i2 = ir(2), i3 = ir(3);
            set_mac(1, i3 * d2 - i2 * d3), set_mac(2, i1 * d3 - i3 * d1), set_mac(3, i2 * d1 - i1 * d2);
            irs_from_macs();
            break;
        }
        case 0x10: cue_colour(g.d[RGBC]); break;                                                    // DPCS
        case 0x2A: cue_colour(g.d[RGB0]), cue_colour(g.d[RGB0]), cue_colour(g.d[RGB0]); break;      // DPCT
        case 0x11: {                                                                                // INTPL
            s64 v[3] = {(s64)ir(1) << 12, (s64)ir(2) << 12, (s64)ir(3) << 12};
            depth_cue(v);
            break;
        }
        case 0x29: tinted_cued(); break;                                                            // DCPL
        case 0x12: mvmva(op); break;                                                                // MVMVA
        case 0x13: light(0), background(), tinted_cued(); break;                                    // NCDS
        case 0x16:                                                                                  // NCDT
            for (int n = 0; n < 3; n++)
                light(n), background(), tinted_cued();
            break;
        case 0x14: background(), tinted_cued(); break;                                              // CDP
        case 0x1B: light(0), background(), tinted(); break;                                         // NCCS
        case 0x3F:                                                                                  // NCCT
            for (int n = 0; n < 3; n++)
                light(n), background(), tinted();
            break;
        case 0x1C: background(), tinted(); break;                                                   // CC
        case 0x1E: light(0), background(), push_colour(); break;                                    // NCS
        case 0x20:                                                                                  // NCT
            for (int n = 0; n < 3; n++)
                light(n), background(), push_colour();
            break;
        case 0x28:                                                                                  // SQR
            for (int i = 1; i <= 3; i++)
                set_mac(i, (s64)ir(i) * ir(i));
            irs_from_macs();
            break;
        case 0x2D:                                                                                  // AVSZ3
            average(lo16(g.c[ZSF3]), (s64)g.d[SZ1] + g.d[SZ2] + g.d[SZ3]);
            break;
        case 0x2E:                                                                                  // AVSZ4
            average(lo16(g.c[ZSF4]), (s64)g.d[SZ0] + g.d[SZ1] + g.d[SZ2] + g.d[SZ3]);
            break;
        case 0x3D:                                                                                  // GPF
            for (int i = 1; i <= 3; i++)
                set_mac(i, (s64)ir(i) * ir(0));
            irs_from_macs();
            push_colour();
            break;
        case 0x3E:                                                                                  // GPL
            for (int i = 1; i <= 3; i++)
                set_mac(i, ((s64)mac(i) << shift) + (s64)ir(i) * ir(0));
            irs_from_macs();
            push_colour();
            break;
        }
        g.c[FLAG] = flag | (flag & F_ERRORS ? F_ERROR : 0);
    }
    ALWAYS void average(s32 scale, s64 sum) { g.d[OTZ] = (u32)clamp(set_mac0(scale * sum) >> 12, 0, 0xFFFF, F_SZ3); }
};

}

template <uint32_t op> void gte_one(Gte &g) { Unit<(op >> 19 & 1) ? 12 : 0, (op >> 10 & 1) != 0>(g).run(op); }
#define GTE_MAKE(word) template void gte_one<word>(Gte &);
GTE_COMMANDS(GTE_MAKE)

// Any other one: only the checks give those
__attribute__((minsize)) void gte_any(Gte &g, uint32_t op)
{
    switch ((op >> 18 & 2) | (op >> 10 & 1)) {
    case 0: return Unit<0, false>(g).run(op);
    case 1: return Unit<0, true>(g).run(op);
    case 2: return Unit<12, false>(g).run(op);
    default: return Unit<12, true>(g).run(op);
    }
}
