// The machine the translated code runs on: registers, memory, calls by address, events.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>

#include "gte.h"

typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;

struct Ctx {
    u32 r[32];          // r[0] stays 0
    u32 hi, lo;
    u32 cop0[32];
    Gte gte;
};

typedef void (*Fn)(Ctx &);
struct PsxFunc { u32 addr; Fn fn; };
extern const PsxFunc g_functions[];     // in the order of the addresses, made by the generator
extern const int g_function_count;

// All memory in one piece, by the low 24 bits of an address: the RAM at 0, the scratchpad at 800000h, the port's own at A00000h. So one look at
// the address is enough, and no branch for what most of them are. Of the 16 MB only what is used takes room.
extern u8 g_memory[0x1000000];
constexpr u32 RAM_SIZE = 0x200000;
constexpr u8 *g_ram = g_memory;
constexpr u8 *g_scratch = g_memory + 0x800000;
// Memory of the port's own at addresses where the console has none, for what does not fit into its 2 MB. The GPU's lists reach it too.
constexpr u32 EXTRA_RAM = 0x80A00000, EXTRA_SIZE = 0x600000;
constexpr u8 *g_extra = g_memory + (EXTRA_RAM & 0xFFFFFF);

// Numbers of the game's code that the port may change: tools/recomp/tuned.txt. These are the game's own.
struct Tune {
    u32 depth_last = 0xBB3, depth_last_less = 0u - 0xBB3;
    u32 fine_things = 0x6400;
    u32 split_ground = 0x190, split_least = 0, split_behind = 0;
    u32 aside = 128u << 16, aside_less = 0u - (128u << 16);
    u32 car_range = 200u << 16;
    u32 car_range_two = 150u << 16;
};
extern Tune g_tune;

// ---- calls by address ------------------------------------------------------
Fn psx_lookup(u32 addr);                // nullptr if no function starts there
void psx_call(Ctx &c, u32 addr);        // a function of the game, or a table of the BIOS (0xA0, 0xB0, 0xC0)

// ---- what the port provides: runtime/events.cpp, runtime/bios.cpp -------------
// Not 0: something waits for psx_poll(). Another thread sets it. It is atomic so that a loop that waits reads it every time round:
// of a plain int the compiler would keep the first value. Memory is only changed by psx_poll(), on the game's own thread.
extern std::atomic<int> g_due;
inline bool psx_due() { return __builtin_expect(g_due.load(std::memory_order_relaxed), 0); }
void psx_poll(Ctx &c);
// Nearly every load and store of the game may end in one of these two, and next to none does. So they are set apart from the code around, and what is in
// registers stays there over the call: else each of the game's functions would have to put it elsewhere for the case. That is a quarter of its code.
#if defined(__clang__) && (defined(__aarch64__) || defined(__x86_64__)) && !defined(_WIN32)
#define PSX_RARE __attribute__((cold, preserve_most))
#else
#define PSX_RARE __attribute__((cold))
#endif
PSX_RARE u32 psx_io_read(u32 addr, int size);       // everything that is neither RAM nor scratchpad
PSX_RARE void psx_io_write(u32 addr, u32 value, int size);
void psx_bios(Ctx &c, u32 table);       // the function's number is in t1
void psx_syscall(Ctx &c, u32 pc);
[[noreturn]] void psx_break(Ctx &c, u32 pc);
u32 psx_mfc0(Ctx &c, int reg);
void psx_mtc0(Ctx &c, int reg, u32 value);
void psx_rfe(Ctx &c);
[[noreturn]] void psx_fatal(const Ctx *c, const char *format, ...) __attribute__((format(printf, 2, 3)));

// ---- memory ------------------------------------------------------------------
// RAM is there in KUSEG, KSEG0 and KSEG1. The console has it four times over in the first 8 MB of each; the game only uses the first.
// Whether an address is a device; p are its low 24 bits, its place in g_memory. An address that is nothing at all is not noticed, but for the
// checks (PSX_STRICT): there it stops the game.
inline bool psx_device(u32 a, u32 p)
{
#ifdef PSX_STRICT
    const u32 q = a & 0x1FFFFFFF;
    if (q >= RAM_SIZE && q - 0x1F800000 >= 0x400 && q - (EXTRA_RAM & 0x1FFFFFFF) >= EXTRA_SIZE)
        return true;                            // psx_io_read() and psx_io_write() know the devices, and stop at the rest
#endif
    (void)a;
    return p - 0x801000 < (EXTRA_RAM & 0xFFFFFF) - 0x801000;
}
// nullptr: a device
inline u8 *psx_host(u32 a)
{
    const u32 p = a & 0xFFFFFF;
    return __builtin_expect(psx_device(a, p), 0) ? nullptr : g_memory + p;
}

// These do not go by psx_host(): with -fwrapv the compiler does not take for granted that g_memory + p is no nullptr, and would look a second time.
inline u32 LB(u32 a)
{
    const u32 p = a & 0xFFFFFF;
    if (__builtin_expect(!psx_device(a, p), 1))
        return g_memory[p];
    return psx_io_read(a, 1) & 0xFF;
}
inline u32 LH(u32 a)
{
    const u32 p = a & 0xFFFFFE;
    u16 v;
    if (__builtin_expect(!psx_device(a, p), 1))
        return memcpy(&v, g_memory + p, 2), v;
    return psx_io_read(a, 2) & 0xFFFF;
}
inline u32 LW(u32 a)
{
    const u32 p = a & 0xFFFFFC;
    u32 v;
    if (__builtin_expect(!psx_device(a, p), 1))
        return memcpy(&v, g_memory + p, 4), v;
    return psx_io_read(a, 4);
}
inline void SB(u32 a, u32 v)
{
    const u32 p = a & 0xFFFFFF;
    if (__builtin_expect(!psx_device(a, p), 1))
        g_memory[p] = (u8)v;
    else
        psx_io_write(a, v & 0xFF, 1);
}
inline void SH(u32 a, u32 v)
{
    const u32 p = a & 0xFFFFFE;
    u16 x = (u16)v;
    if (__builtin_expect(!psx_device(a, p), 1))
        memcpy(g_memory + p, &x, 2);
    else
        psx_io_write(a, x, 2);
}
inline void SW(u32 a, u32 v)
{
    const u32 p = a & 0xFFFFFC;
    if (__builtin_expect(!psx_device(a, p), 1))
        memcpy(g_memory + p, &v, 4);
    else
        psx_io_write(a, v, 4);
}

// ---- screen points -------------------------------------------------------------
// Where the game has put a point that the GTE projected (it always does that by SWC2): the exact point, by address. It holds as long as
// the word there is still the same. The drawing takes it from here, see gpu_exact() in gpu.h.
struct ScreenPoint { u32 word; Exact exact; };
// Of bytes, as those are zero without a program: else the members of Exact that have a value make one that writes to all 50 MB of it at the start.
alignas(ScreenPoint) inline u8 g_point_bytes[(RAM_SIZE + 0x400 + EXTRA_SIZE) / 4 * sizeof(ScreenPoint)];
inline auto &g_points = reinterpret_cast<ScreenPoint (&)[sizeof g_point_bytes / sizeof(ScreenPoint)]>(g_point_bytes);
inline u32 psx_word_index(const u8 *host)       // of a word in RAM, in the scratchpad, which comes after it, or in the port's own memory
{
    const uintptr_t r = (uintptr_t)host - (uintptr_t)g_ram, s = (uintptr_t)host - (uintptr_t)g_scratch;
    return (u32)(r < RAM_SIZE ? r : s < 0x400 ? RAM_SIZE + s : RAM_SIZE + 0x400 + ((uintptr_t)host - (uintptr_t)g_extra)) / 4;
}
inline ScreenPoint *psx_point(u32 a)
{
    const u8 *h = psx_host(a & ~3u);
    return h ? &g_points[psx_word_index(h)] : nullptr;
}
inline void SXY(u32 a, const Gte &g, int reg)   // SWC2 of SXY0-SXY2, SXYP
{
    u32 v = gte_mfc2(g, reg);
    SW(a, v);
    if (ScreenPoint *p = gte_points ? psx_point(a) : nullptr)
        *p = {v, g.exact[reg == 15 ? 2 : reg - 12]};
}
// The same in the functions that take places in 1/256 m instead of 1/64
inline void SXY_NEAR(u32 a, const Gte &g, int reg)
{
    SXY(a, g, reg);
    if (gte_points && g.guessed[reg == 15 ? 2 : reg - 12])
        if (ScreenPoint *p = psx_point(a))
            p->exact.z /= 4;
}
// SXY of a point of a piece of a near quadrangle, see "exact points" in native_gpu.cpp. The port has put the exact point down eight bytes
// before the word, at the point's place in the game's own record of it.
inline void SXY_PIECE(u32 a, const Gte &g, int reg)
{
    SXY_NEAR(a, g, reg);
    if (!gte_points)
        return;
    ScreenPoint *to = psx_point(a), *known = psx_point(a - 8);
    if (to && known && known->exact.z != 0)
        to->exact = known->exact;
}
// LW and SW in the functions that copy such points into the packets for the GPU: the point goes along with the word, in p.
inline u32 LWP(u32 a, ScreenPoint &p)
{
    if (gte_points) {
        const ScreenPoint *q = psx_point(a);
        p = q ? *q : ScreenPoint{};
    }
    return LW(a);
}
inline void SWP(u32 a, u32 v, const ScreenPoint &p)
{
    SW(a, v);
    if (ScreenPoint *q = gte_points ? psx_point(a) : nullptr)
        *q = p.word == v ? p : ScreenPoint{};
}
