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

uint32_t gte_mfc2(const Gte &g, int reg);
void gte_mtc2(Gte &g, int reg, uint32_t value);
uint32_t gte_cfc2(const Gte &g, int reg);
void gte_ctc2(Gte &g, int reg, uint32_t value);
void gte_cmd(Gte &g, uint32_t op);
