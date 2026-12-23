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
Known<3, 3> moves;

struct FineVertex { s16 x, y, z; u16 round; float place[3]; };
FineVertex vertices[4096];
u16 vertices_round = 1;
FineVertex &vertex_slot(s32 x, s32 y, s32 z) { return vertices[((u32)x * 73856093u ^ (u32)y * 19349663u ^ (u32)z * 83492791u) >> 7 & 4095]; }

// What is loaded now, looked up when it is first needed after a change
bool loaded_stale = true;
const float *loaded_turn, *loaded_move;
float loaded_flip;                                          // 1 or -1: nothing but the screen's y the other way round, or not even that
void look_up(const Gte &g)
{
    loaded_stale = false;
    const u32 *c = g.c;
    const bool plain = c[0] == 0x1000 && !c[1] && ((u16)c[2] == 0x1000 || (u16)c[2] == 0xF000) && !(c[2] >> 16) && !c[3] && c[4] == 0x1000;
    loaded_flip = plain && !c[5] && !c[6] && !c[7] ? ((u16)c[2] == 0x1000 ? 1.0f : -1.0f) : 0.0f;
    loaded_turn = turns.find(c);
    loaded_move = loaded_turn ? moves.find(c + 5) : nullptr;
}
}

void gte_fine_turn(const u32 cut[5], const float matrix[9]) { turns.add(cut, matrix), loaded_stale = true; }
void gte_fine_move(const u32 cut[3], const float move[3]) { moves.add(cut, move), loaded_stale = true; }
void gte_fine_vertex(int x, int y, int z, const float place[3])
{
    vertex_slot((s16)x, (s16)y, (s16)z) = {(s16)x, (s16)y, (s16)z, vertices_round, {place[0], place[1], place[2]}};
}
void gte_fine_forget() { vertices_round = (u16)(vertices_round % 0xFFFF + 1); }
bool gte_fine_now(const Gte &g, float matrix[9])
{
    if (loaded_stale)
        look_up(g);
    if (loaded_turn)
        memcpy(matrix, loaded_turn, 9 * sizeof(float));
    return loaded_turn;
}

namespace {
struct Unit {
    Gte &g;
    u32 flag = 0;
    int shift;              // 12 or 0
    bool lm;                // IR1-3 stop at 0 rather than at -8000h

    Unit(Gte &gte, u32 op) : g(gte), shift(op & 1u << 19 ? 12 : 0), lm(op >> 10 & 1) {}

    s32 ir(int i) const { return lo16(g.d[IR0 + i]); }
    s32 mac(int i) const { return (s32)g.d[MAC0 + i]; }
    s32 control(int reg) const { return (s32)g.c[reg]; }

    s32 clamp(s64 v, s32 low, s32 high, u32 bit)
    {
        if (v < low)
            return flag |= bit, low;
        if (v > high)
            return flag |= bit, high;
        return (s32)v;
    }

    // A step of a sum in accumulator i (1-3): it has 44 bits, and each addition is checked by itself.
    s64 step(int i, s64 v)
    {
        if (v > 0x7FFFFFFFFFF)
            flag |= F_MAC3_POS << (3 - i);
        else if (v < -0x80000000000)
            flag |= F_MAC3_NEG << (3 - i);
        return (s64)((uint64_t)v << 20) >> 20;
    }
    void set_mac(int i, s64 v) { g.d[MAC0 + i] = (u32)(step(i, v) >> shift); }
    s64 set_mac0(s64 v)
    {
        if (v > 0x7FFFFFFF)
            flag |= F_MAC0_POS;
        else if (v < -(s64)0x80000000)
            flag |= F_MAC0_NEG;
        g.d[MAC0] = (u32)v;
        return v;
    }
    void set_ir(int i, s32 v, bool from_zero) { g.d[IR0 + i] = (u32)clamp(v, from_zero ? 0 : -0x8000, 0x7FFF, F_IR3 << (3 - i)); }
    void irs_from_macs()
    {
        for (int i = 1; i <= 3; i++)
            set_ir(i, mac(i), lm);
    }

    void push_sz(s64 v)
    {
        g.d[SZ0] = g.d[SZ1], g.d[SZ1] = g.d[SZ2], g.d[SZ2] = g.d[SZ3];
        g.d[SZ3] = (u32)clamp(v, 0, 0xFFFF, F_SZ3);
    }
    void push_colour()
    {
        u32 v = g.d[RGBC] & 0xFF000000;
        for (int i = 0; i < 3; i++)
            v |= (u32)clamp(mac(i + 1) >> 4, 0, 0xFF, F_COLOUR_B << (2 - i)) << (i * 8);
        g.d[RGB0] = g.d[RGB1], g.d[RGB1] = g.d[RGB2], g.d[RGB2] = v;
    }

    Matrix matrix(int n) const
    {
        const u32 *r = g.c + n * 8;
        return {{{lo16(r[0]), hi16(r[0]), lo16(r[1])}, {hi16(r[1]), lo16(r[2]), hi16(r[2])}, {lo16(r[3]), hi16(r[3]), lo16(r[4])}}};
    }
    Vector vertex(int n) const { return {{lo16(g.d[n * 2]), hi16(g.d[n * 2]), lo16(g.d[n * 2 + 1])}}; }
    Vector irs() const { return {{ir(1), ir(2), ir(3)}}; }

    // One row of matrix * vector + translation * 1000h, before the shift.
    s64 row(int i, const s32 *m, const Vector &v, s32 translation)
    {
        s64 sum = step(i, ((s64)translation << 12) + (s64)m[0] * v.v[0]);
        sum = step(i, sum + (s64)m[1] * v.v[1]);
        return step(i, sum + (s64)m[2] * v.v[2]);
    }
    void transform(const Matrix &m, const Vector &v, int translation)
    {
        for (int i = 1; i <= 3; i++)
            g.d[MAC0 + i] = (u32)(row(i, m.m[i - 1], v, translation ? control(translation + i - 1) : 0) >> shift);
        irs_from_macs();
    }

    u32 divide()
    {
        u32 h = g.c[H] & 0xFFFF, z = g.d[SZ3];
        if (h >= z * 2) {
            flag |= F_DIVIDE;
            return 0x1FFFF;
        }
        int n = __builtin_clz(z) - 16;
        u32 d = z << n;
        u32 u = reciprocal.at[(d - 0x7FC0) >> 7] + 0x101;
        d = (0x2000080 - d * u) >> 8;
        d = (0x80 + d * u) >> 8;
        u32 q = (u32)(((uint64_t)(h << n) * d + 0x8000) >> 16);
        return q > 0x1FFFF ? 0x1FFFF : q;
    }

    void project(int n, bool last)
    {
        Matrix m = matrix(0);
        Vector v = vertex(n);
        s64 z = 0, sums[3];
        for (int i = 1; i <= 3; i++) {
            sums[i - 1] = z = row(i, m.m[i - 1], v, control(TR + i - 1));
            g.d[MAC0 + i] = (u32)(z >> shift);
        }
        if (gte_beyond && shift && z >> 12 > 0 && (z >> 12 > 0xFFFF || std::abs(mac(1)) > 0x7FFF || std::abs(mac(2)) > 0x7FFF))
            return project_beyond(v, sums, last);
        set_ir(1, mac(1), lm);
        set_ir(2, mac(2), lm);
        // the third one's flag looks at the depth, the value at MAC3
        clamp(z >> 12, -0x8000, 0x7FFF, F_IR3);
        s32 low = lm ? 0 : -0x8000, z3 = mac(3);
        g.d[IR0 + 3] = (u32)(z3 < low ? low : z3 > 0x7FFF ? 0x7FFF : z3);
        push_sz(z >> 12);
        s64 q = divide();
        s64 x = set_mac0((q * ir(1) * gte_width >> 12) + control(OFX)) >> 16;
        s64 y = set_mac0(q * ir(2) + control(OFY)) >> 16;
        u32 sx = (u32)clamp(x, -0x400, 0x3FF, F_SX2), sy = (u32)clamp(y, -0x400, 0x3FF, F_SY2);
        g.d[SXY0] = g.d[SXY1], g.d[SXY1] = g.d[SXY2];
        g.d[SXY2] = (sx & 0xFFFF) | sy << 16;
        push_exact(v, sums);
        if (last)
            g.d[IR0] = (u32)clamp(set_mac0(q * lo16(g.c[DQA]) + control(DQB)) >> 12, 0, 0x1000, F_IR0);
    }

    void project_beyond(const Vector &v, const s64 *sums, bool last)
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
        push_exact(v, sums);
        if (last)
            g.d[IR0] = (u32)std::clamp<s64>((q * lo16(g.c[DQA]) + control(DQB)) >> 12, 0, 0x1000);
    }

    // Before the camera, from the uncut matrix and place if they are known. False: they are not.
    bool fine_place(const Vector &v, float *to)
    {
        if (loaded_stale)
            look_up(g);
        if (loaded_flip != 0) {
            const FineVertex &known = vertex_slot(v.v[0], v.v[1], v.v[2]);
            if (known.round != vertices_round || known.x != v.v[0] || known.y != v.v[1] || known.z != v.v[2])
                return false;
            to[0] = known.place[0], to[1] = known.place[1] * loaded_flip, to[2] = known.place[2];
            return true;
        }
        if (!loaded_turn)
            return false;
        const float x = (float)v.v[0] + gte_rest[0], y = (float)v.v[1] + gte_rest[1], z = (float)v.v[2] + gte_rest[2];
        for (int i = 0; i < 3; i++)
            to[i] = loaded_turn[3 * i] * x + loaded_turn[3 * i + 1] * y + loaded_turn[3 * i + 2] * z +
                    (loaded_move ? loaded_move[i] : (float)control(TR + i));
        return true;
    }

    // The same without the unit's rounding and limits. Behind the camera z is negative: no point to draw, but one to work out others from.
    void push_exact(const Vector &v, const s64 *sums)
    {
        g.exact[0] = g.exact[1], g.exact[1] = g.exact[2];
        float at[3];
        if (!gte_fine || !fine_place(v, at))
            for (int i = 0; i < 3; i++)
                at[i] = (float)sums[i] / 4096.0f;
        else if (loaded_flip == 0 && at[2] > 0 && at[2] < 0x1FFF) {
            // the game takes a near place four times as large and projects it once more: 800B3C18
            const float larger[3] = {at[0] * 4, at[1] * 4, at[2] * 4};
            gte_fine_vertex(mac(1) * 4, mac(2) * 4, mac(3) * 4, larger);
        }
        if (at[2] == 0) {
            g.exact[2] = {0, 0, 0};
            return;
        }
        const float q = (float)(g.c[H] & 0xFFFF) / at[2];
        g.exact[2] = {at[0] * q * ((float)gte_width / 4096.0f) + (float)control(OFX) / 65536.0f, at[1] * q + (float)control(OFY) / 65536.0f, at[2]};
    }

    void mvmva(u32 op)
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
            if (gte_fine && mx == 0 && cv == 0 && shift && fine_place(v, place))
                gte_fine_vertex(mac(1), mac(2), mac(3), place);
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
    void depth_cue(const s64 *v)
    {
        for (int i = 1; i <= 3; i++) {
            s64 way = step(i, ((s64)control(FC + i - 1) << 12) - v[i - 1]) >> shift;
            set_ir(i, (s32)way, false);
        }
        for (int i = 1; i <= 3; i++)
            set_mac(i, (s64)ir(i) * ir(0) + v[i - 1]);
        irs_from_macs();
        push_colour();
    }
    void tint(s64 *v) const
    {
        for (int i = 1; i <= 3; i++)
            v[i - 1] = (s64)(colour(i, g.d[RGBC]) * ir(i)) << 4;
    }
    void tinted()
    {
        s64 v[3];
        tint(v);
        for (int i = 1; i <= 3; i++)
            set_mac(i, v[i - 1]);
        irs_from_macs();
        push_colour();
    }
    void tinted_cued()
    {
        s64 v[3];
        tint(v);
        depth_cue(v);
    }
    void cue_colour(u32 from)
    {
        s64 v[3];
        for (int i = 1; i <= 3; i++)
            v[i - 1] = (s64)colour(i, from) << 16;
        depth_cue(v);
    }
    void light(int n) { transform(matrix(1), vertex(n), 0); }
    void background() { transform(matrix(2), irs(), BK); }

    void run(u32 op)
    {
        switch (op & 0x3F) {
        case 0x01: project(0, true); break;                                                         // RTPS
        case 0x30: project(0, false), project(1, false), project(2, true); break;                   // RTPT
        case 0x06: {                                                                                // NCLIP
            s64 x0 = lo16(g.d[SXY0]), y0 = hi16(g.d[SXY0]), x1 = lo16(g.d[SXY1]), y1 = hi16(g.d[SXY1]);
            s64 x2 = lo16(g.d[SXY2]), y2 = hi16(g.d[SXY2]);
            set_mac0(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1);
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
    void average(s32 scale, s64 sum) { g.d[OTZ] = (u32)clamp(set_mac0(scale * sum) >> 12, 0, 0xFFFF, F_SZ3); }
};

u32 leading(u32 v)
{
    if (v & 0x80000000)
        v = ~v;
    return v ? (u32)__builtin_clz(v) : 32;
}
}

uint32_t gte_mfc2(const Gte &g, int reg)
{
    switch (reg) {
    case SXYP: return g.d[SXY2];
    case IRGB:
    case ORGB: {
        u32 v = 0;
        for (int i = 0; i < 3; i++) {
            s32 x = lo16(g.d[IR0 + 1 + i]) >> 7;
            v |= (u32)(x < 0 ? 0 : x > 0x1F ? 0x1F : x) << (i * 5);
        }
        return v;
    }
    case LZCR: return leading(g.d[LZCS]);
    }
    return g.d[reg];
}

void gte_mtc2(Gte &g, int reg, uint32_t v)
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11: g.d[reg] = (u32)lo16(v); break;
    case OTZ: case SZ0: case SZ1: case SZ2: case SZ3: g.d[reg] = (u16)v; break;
    case SXY0: case SXY1: case SXY2: g.d[reg] = v, g.exact[reg - SXY0] = {0, 0, 0}; break;
    case SXYP:
        g.d[SXY0] = g.d[SXY1], g.d[SXY1] = g.d[SXY2], g.d[SXY2] = v;
        g.exact[0] = g.exact[1], g.exact[1] = g.exact[2], g.exact[2] = {0, 0, 0};
        break;
    case IRGB:
        for (int i = 0; i < 3; i++)
            g.d[IR0 + 1 + i] = (v >> (i * 5) & 0x1F) << 7;
        break;
    case ORGB: case LZCR: break;
    default: g.d[reg] = v;
    }
}

uint32_t gte_cfc2(const Gte &g, int reg) { return g.c[reg]; }

void gte_ctc2(Gte &g, int reg, uint32_t v)
{
    loaded_stale |= reg < 8;
    switch (reg) {
    case 4: case 12: case 20: case H: case DQA: case ZSF3: case ZSF4: g.c[reg] = (u32)lo16(v); break;   // H too, though it is unsigned
    case FLAG: g.c[reg] = (v & 0x7FFFF000) | (v & F_ERRORS ? F_ERROR : 0); break;
    default: g.c[reg] = v;
    }
}

void gte_cmd(Gte &g, uint32_t op) { Unit(g, op).run(op); }
