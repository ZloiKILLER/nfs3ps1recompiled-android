// Starts the game as the console's BIOS does: its program from the disc into memory, then its first instruction.
#include <string>

#include "addresses.h"
#include "disc.h"
#include "events.h"
#include "port.h"

void disc_use(Disc *d);

namespace {
bool g_fixed_clock;

u32 word(const std::string &d, size_t at)
{
    u32 v;
    memcpy(&v, d.data() + at, 4);
    return v;
}
}

void port_fixed_clock() { g_fixed_clock = true; }

void port_run(Disc *disc)
{
    std::string program;
    std::string serial, why;
    u32 lba, length;
    if (disc_edition(disc, serial, why, &program) != Edition::RIGHT)
        host_stop(why.c_str());
    if (!disc_find(disc, EDITION_PROGRAM, lba, length))
        psx_fatal(nullptr, "%s is not the edition this library is made of", serial.c_str());
    u32 entry = word(program, 0x10), to = word(program, 0x18), size = word(program, 0x1C);
    if (size > program.size() - 0x800 || (to & 0x1FFFFF) + size > RAM_SIZE)
        psx_fatal(nullptr, "the program's header is damaged");
    memcpy(g_ram + (to & 0x1FFFFF), program.data() + 0x800, size);
    disc_use(disc);

    static Ctx c;
    c.cop0[12] = 1;                             // interrupts are let in
    c.r[29] = c.r[30] = word(program, 0x30);
    ev_start(g_fixed_clock);
    psx_call(c, entry);
    psx_fatal(&c, "the game has returned");
}
