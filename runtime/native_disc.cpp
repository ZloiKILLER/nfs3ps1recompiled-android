// EA's sector reader: a position, a buffer, a number of sectors. The sectors come one by one as events, as from the drive, only much
// faster. The game's own file system and queues above it stay as they are.
#include "addresses.h"
#include "disc.h"
#include "events.h"
#include "port.h"

namespace {
constexpr u64 SECTOR_CYCLES = CPU_HZ / 5000;    // about 10 MB a second
constexpr u32 TRACK_START = 150;                // the reader counts sectors from the disc's start, 2 seconds before the first
constexpr u32 READY = at(0x80126ABC);
constexpr u32 START = at(0x80126D1C), ROOT_SIZE = at(0x80126D28), ROOT = at(0x80126D30);
constexpr u32 BUFFER = at(0x80126D48), CALLBACK = at(0x80126D50), SECTOR = at(0x80126D5C), LEFT = at(0x80126D88);
constexpr u32 STOP = at(0x80126AE4);
constexpr u32 COUNT = at(0x80126DC4);
constexpr u32 VOLUME = at(0x801303B0);              // the reader's buffer of a sector
constexpr u32 SAVE_GP = at(0x801252A0);             // gp for handlers

Disc *g_disc;

void copy_sector(u32 sector, u32 to)
{
    u8 raw[2352];
    if (!disc_read_raw(g_disc, sector - TRACK_START, raw))
        psx_fatal(nullptr, "sector %u of the disc cannot be read", sector - TRACK_START);
    for (int i = 0; i < 2048; i++)
        SB(to + i, raw[24 + i]);
}
}

void disc_use(Disc *d) { g_disc = d, disc_ahead(d); }
Disc *disc_used() { return g_disc; }

// Finds the volume and its root directory
void N_DiscStart(Ctx &c)
{
    SW(SAVE_GP, c.r[28]);
    if (!LW(READY)) {
        SW(START, TRACK_START);
        copy_sector(TRACK_START + 16, VOLUME);
        SW(SECTOR, TRACK_START + 17);
        SW(ROOT, LW((VOLUME + 0x9E) & ~3u) >> 16 | LW((VOLUME + 0xA2) & ~3u) << 16);
        SW(ROOT_SIZE, LW((VOLUME + 0xA6) & ~3u) >> 16 | LW((VOLUME + 0xAA) & ~3u) << 16);
        SW(READY, 1);
    }
    c.r[2] = 1;
}

void N_DiscSeek(Ctx &c)
{
    ev_cancel(EV_SECTOR);
    SW(STOP, 0);
    SW(LEFT, 0);
    SW(SECTOR, c.r[4] + LW(START));
}

void N_DiscRead(Ctx &c)
{
    SW(BUFFER, c.r[4]);
    SW(LEFT, c.r[5]);
    ev_schedule(EV_SECTOR, SECTOR_CYCLES);
}

// The same, and stays till all is there: with a callback of its own that sets a flag, as in the game
void N_DiscReadAndWait(Ctx &c)
{
    constexpr u32 DONE = at(0x80126A30), SET_DONE = at(0x800E781C);
    u32 callback = LW(CALLBACK);
    SW(DONE, 0);
    SW(CALLBACK, SET_DONE);
    N_DiscRead(c);
    while (!LW(DONE))
        ev_wait(c);
    SW(CALLBACK, callback);
}

void disc_sector(Ctx &c)
{
    if ((s32)LW(LEFT) > 0) {
        // One that is not there yet comes later, as from a slow drive; the game does not stand still for it.
        if (!ev_fixed() && !disc_ready(g_disc, LW(SECTOR) - TRACK_START))
            return ev_schedule(EV_SECTOR, SECTOR_CYCLES);
        copy_sector(LW(SECTOR), LW(BUFFER));
        SW(BUFFER, LW(BUFFER) + 2048);
        SW(SECTOR, LW(SECTOR) + 1);
        SW(COUNT, LW(COUNT) + 1);
        SW(LEFT, LW(LEFT) - 1);
        if ((s32)LW(LEFT) > 0)
            return ev_schedule_after(EV_SECTOR, SECTOR_CYCLES);
        Ctx saved = c;
        c.r[28] = LW(SAVE_GP);
        ev_interrupt(c, LW(CALLBACK), 0);       // it may ask for the next read
        c = saved;
    }
}
