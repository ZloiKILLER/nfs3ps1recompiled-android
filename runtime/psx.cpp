#include "psx.h"

alignas(4096) u8 g_ram[RAM_SIZE];
alignas(64) u8 g_scratch[0x400];
alignas(64) u8 g_extra[EXTRA_SIZE];
Tune g_tune;

namespace {
// The function that starts at each word of RAM, by its number in g_functions plus 1.
struct Index {
    u16 at[RAM_SIZE / 4] = {};
    Index()
    {
        for (int i = 0; i < g_function_count; i++)
            at[(g_functions[i].addr & (RAM_SIZE - 1)) / 4] = (u16)(i + 1);
    }
};
}

Fn psx_lookup(u32 addr)
{
    static const Index index;
    if ((addr & 0x1FFFFFFF) >= RAM_SIZE || addr & 3)
        return nullptr;
    int i = index.at[(addr & (RAM_SIZE - 1)) / 4];
    return i ? g_functions[i - 1].fn : nullptr;
}

void psx_call(Ctx &c, u32 addr)
{
    if (Fn f = psx_lookup(addr))
        return f(c);
    if (addr == 0xA0 || addr == 0xB0 || addr == 0xC0)
        return psx_bios(c, addr);
    psx_fatal(&c, "call of %08X, which is no function", addr);
}
