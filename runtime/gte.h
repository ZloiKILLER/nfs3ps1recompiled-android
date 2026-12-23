// The PS1's geometry engine (COP2), integer for integer, FLAG included.
#pragma once
#include <cstdint>

// A point on the screen as it was before it was cut to whole pixels, and its depth. z is 0 if that is not known.
struct Exact {
    float x, y, z;
    int16_t u = 0, v = 0;       // what is to be added to the texture's coordinates there, in 256ths of a texel: see N_MiddlePoint()
};

struct Gte {
    uint32_t d[32];         // as MFC2 gives them, but for 15, 28, 29 and 31, which are worked out when read
    uint32_t c[32];         // as CFC2 gives them
    Exact exact[3];         // of SXY0-SXY2; nothing the game can see
};

// How much of its width a projected picture has, of 4096: less for a window wider than 4:3, over which the picture is then stretched.
extern int gte_width;

// While this is on, a point beyond the unit's limits (1023 m before the camera, 512 m to its side) goes where it belongs. SZ and OTZ then have
// more bits than on the PS1, and FLAG says nothing.
inline bool gte_beyond = false;

// The game cuts its matrices to 1/4096 and its places to 1/64 m before the GTE gets them, which near the camera is several pixels of a finer
// picture: what moves smoothly jumps from one to the next. While gte_fine is on, the exact points come from the uncut ones. Who loads the
// GTE says what they were (native_fine.cpp); they are found again by the cut words, so it does not matter how these get there.
inline bool gte_fine = false;
void gte_fine_turn(const uint32_t cut[5], const float matrix[9]);       // the words as in control registers 0-4; the matrix by rows
void gte_fine_move(const uint32_t cut[3], const float move[3]);         // as in 5-7, in the same unit
void gte_fine_vertex(int x, int y, int z, const float place[3]);        // a point the game has turned itself and only projects by the GTE
void gte_fine_forget();                                                 // the vertices so far
inline float gte_rest[3] = {};                                              // what was cut off a place that is added to every vertex
bool gte_fine_now(const Gte &g, float matrix[9]);                       // the one that is loaded, if it is known

inline bool gte_stale = true;           // the matrix or the place has changed since gte_fine looked for them
// Whether anybody wants the exact points. If not they are not worked out, nor carried along with the words (psx.h).
inline bool gte_points = true;

// ---- the instructions ------------------------------------------------------------
// The register and the command are numbers in the game's code: of all this the compiler leaves the one line that applies.
inline uint32_t gte_mfc2(const Gte &g, int reg)
{
    switch (reg) {
    case 15: return g.d[14];
    case 28:                                    // IR1-3 as a colour
    case 29: {
        uint32_t v = 0;
        for (int i = 0; i < 3; i++) {
            const int32_t x = (int16_t)g.d[9 + i] >> 7;
            v |= (uint32_t)(x < 0 ? 0 : x > 0x1F ? 0x1F : x) << (i * 5);
        }
        return v;
    }
    case 31: {                                  // how many bits of register 30 are like its first
        const uint32_t v = g.d[30] & 0x80000000 ? ~g.d[30] : g.d[30];
        return v ? (uint32_t)__builtin_clz(v) : 32;
    }
    }
    return g.d[reg];
}

inline void gte_mtc2(Gte &g, int reg, uint32_t v)
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11: g.d[reg] = (uint32_t)(int16_t)v; break;
    case 7: case 16: case 17: case 18: case 19: g.d[reg] = (uint16_t)v; break;
    case 12: case 13: case 14: g.d[reg] = v, g.exact[reg - 12] = {0, 0, 0}; break;
    case 15:
        g.d[12] = g.d[13], g.d[13] = g.d[14], g.d[14] = v;
        g.exact[0] = g.exact[1], g.exact[1] = g.exact[2], g.exact[2] = {0, 0, 0};
        break;
    case 28:
        for (int i = 0; i < 3; i++)
            g.d[9 + i] = (v >> (i * 5) & 0x1F) << 7;
        break;
    case 29: case 31: break;
    default: g.d[reg] = v;
    }
}

inline uint32_t gte_cfc2(const Gte &g, int reg) { return g.c[reg]; }

inline void gte_ctc2(Gte &g, int reg, uint32_t v)
{
    if (reg < 8)
        gte_stale = true;
    switch (reg) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30: g.c[reg] = (uint32_t)(int16_t)v; break;   // 26 too, though it is unsigned
    case 31: g.c[reg] = (v & 0x7FFFF000) | (v & 0x7F87E000 ? 1u << 31 : 0); break;
    default: g.c[reg] = v;
    }
}

// Those that the game gives by the thousand in each picture have functions of their own.
constexpr uint32_t GTE_RTPS = 0x180001, GTE_RTPT = 0x280030, GTE_NCLIP = 0x1400006, GTE_AVSZ4 = 0x168002E, GTE_TURN = 0x480012;
void gte_rtps(Gte &g);
void gte_rtpt(Gte &g);
void gte_nclip(Gte &g);
void gte_avsz4(Gte &g);
void gte_turn(Gte &g);                  // MVMVA: matrix * V0 + place
void gte_any(Gte &g, uint32_t op);
inline void gte_cmd(Gte &g, uint32_t op)
{
    switch (op) {
    case GTE_RTPS: return gte_rtps(g);
    case GTE_RTPT: return gte_rtpt(g);
    case GTE_NCLIP: return gte_nclip(g);
    case GTE_AVSZ4: return gte_avsz4(g);
    case GTE_TURN: return gte_turn(g);
    default: return gte_any(g, op);
    }
}
