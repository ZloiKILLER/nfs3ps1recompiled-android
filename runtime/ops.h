// Instructions that take more than an expression. Included by the generated code only.
#pragma once
#include "psx.h"

inline void op_mult(u32 a, u32 b, u32 &hi, u32 &lo)
{
    u64 v = (u64)((s64)(s32)a * (s32)b);
    hi = (u32)(v >> 32), lo = (u32)v;
}
inline void op_multu(u32 a, u32 b, u32 &hi, u32 &lo)
{
    u64 v = (u64)a * b;
    hi = (u32)(v >> 32), lo = (u32)v;
}
// The R3000A has no exception for a division: these are the results it gives for the cases C++ leaves open.
inline void op_div(u32 a, u32 b, u32 &hi, u32 &lo)
{
    if (b == 0)
        hi = a, lo = (s32)a < 0 ? 1 : 0xFFFFFFFF;
    else if (a == 0x80000000 && b == 0xFFFFFFFF)
        hi = 0, lo = a;
    else
        hi = (u32)((s32)a % (s32)b), lo = (u32)((s32)a / (s32)b);
}
inline void op_divu(u32 a, u32 b, u32 &hi, u32 &lo)
{
    if (b == 0)
        hi = a, lo = 0xFFFFFFFF;
    else
        hi = a % b, lo = a / b;
}

// Unaligned words, little endian: lwr takes the bytes from the address up, lwl the bytes from the address down.
inline u32 op_lwl(u32 a, u32 v)
{
    u32 s = (a & 3) * 8, w = LW(a & ~3u);
    return (v & (0x00FFFFFFu >> s)) | w << (24 - s);
}
inline u32 op_lwr(u32 a, u32 v)
{
    u32 s = (a & 3) * 8, w = LW(a & ~3u);
    return s ? (v & (0xFFFFFFFFu << (32 - s))) | w >> s : w;
}
inline void op_swl(u32 a, u32 v)
{
    u32 s = (a & 3) * 8, w = LW(a & ~3u);
    SW(a & ~3u, s == 24 ? v : (w & (0xFFFFFFFFu << (s + 8))) | v >> (24 - s));
}
inline void op_swr(u32 a, u32 v)
{
    u32 s = (a & 3) * 8, w = LW(a & ~3u);
    SW(a & ~3u, (w & ~(0xFFFFFFFFu << s)) | v << s);
}
