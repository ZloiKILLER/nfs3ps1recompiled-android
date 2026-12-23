// The model of the sound chip, runtime/spu.cpp, alone, with a clock of its own.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "events.h"
#include "port.h"
#include "spu.h"

u8 g_ram[0x200000], g_scratch[0x400];
u8 g_extra[EXTRA_SIZE];
void psx_fatal(const Ctx *, const char *text, ...) { printf("fatal: %s\n", text), exit(3); }
std::vector<int16_t> g_heard;   // pairs
void host_sound(const int16_t *samples, int count) { g_heard.insert(g_heard.end(), samples, samples + count * 2); }
u32 psx_io_read(u32, int) { return 0; }
void psx_io_write(u32, u32, int) {}

namespace {
u64 g_now;
u64 g_sound_at = ~0ull;         // when EV_SOUND is due
int g_interrupts, g_failures;
Ctx g_c;
constexpr u32 PITCH = 4, START = 6, ADSR1 = 8, ADSR2 = 10, LEVEL = 12, REPEAT = 14, ON = 0x188, OFF = 0x18C, ENDED = 0x19C, IRQ = 0x1A4,
              TO = 0x1A6, FIFO = 0x1A8, CONTROL = 0x1AA, STATUS = 0x1AE, MASTER = 0x180;

void check(bool good, const char *what)
{
    if (!good)
        g_failures++;
    printf("%s %s\n", good ? "ok  " : "FAIL", what);
}
// goes on by samples, handling the event at its time
void samples(u64 n)
{
    u64 end = g_now + n * 768;
    while (g_sound_at <= end) {
        g_now = g_sound_at > g_now ? g_sound_at : g_now;
        g_sound_at = ~0ull;
        sys_sound(g_c);
    }
    g_now = end;
}
// blocks of 28 samples at an address, their flags from a list
void blocks(u32 at, std::initializer_list<int> flags)
{
    for (int f : flags)
        memset(g_sound_ram + at, 0, 16), g_sound_ram[at + 1] = (u8)f, at += 16;
}
void voice(int n, u32 at, u32 pitch, u32 adsr1 = 0x000F, u32 adsr2 = 0)       // attack at once, no decay, level stays
{
    spu_write(n * 16 + PITCH, pitch), spu_write(n * 16 + START, at / 8), spu_write(n * 16 + ADSR1, adsr1), spu_write(n * 16 + ADSR2, adsr2);
}
}

u64 ev_now() { return g_now; }
void ev_schedule(Event e, u64 cycles)
{
    if (e == EV_SOUND)
        g_sound_at = g_now + cycles;
}
void sound_interrupt(Ctx &) { g_interrupts++; }

int main()
{
    g_now = 768;
    spu_write(CONTROL, 0xC000);

    blocks(0x1000, {0, 0, 1});
    voice(3, 0x1000, 0x1000);
    spu_write(ON, 8);
    check(spu_read(3 * 16 + LEVEL) != 0, "a voice just started is not at 0");
    samples(50);
    check(spu_read(3 * 16 + LEVEL) >= 0x7000 && !(spu_read(ENDED) & 8), "it plays");
    voice(3, 0x1000, 0x1000);
    spu_write(ON, 8);
    samples(3 * 28 - 1);
    check(!(spu_read(ENDED) & 8) && spu_read(3 * 16 + LEVEL), "a sound of 3 blocks lasts 84 samples");
    samples(1);
    check(spu_read(ENDED) & 8 && !spu_read(3 * 16 + LEVEL), "and is over then");
    spu_write(ON, 8);
    check(!(spu_read(ENDED) & 8), "starting it again clears the mark of the end");
    spu_write(3 * 16 + PITCH, 0x800);
    samples(3 * 56 - 1);
    check(!(spu_read(ENDED) & 8), "at half the pitch it lasts twice as long");
    samples(1);
    check(spu_read(ENDED) & 8, "and no longer");

    blocks(0x2000, {0, 4, 0, 3});
    voice(20, 0x2000, 0x1000);
    spu_write(ON + 2, 1 << 4);
    samples(4 * 28 + 10);
    check(spu_read(ENDED + 2) & 1 << 4 && spu_read(20 * 16 + LEVEL) && spu_read(20 * 16 + REPEAT) == 0x2010 / 8, "a loop goes back to its mark and plays on");
    samples(44100);
    check(spu_read(20 * 16 + LEVEL) == 0x7FFF, "for as long as it is wanted");

    spu_write(20 * 16 + ADSR2, 0x000C);         // release: straight down, 12
    spu_write(OFF + 2, 1 << 4);
    samples(2);
    u32 level = spu_read(20 * 16 + LEVEL);
    check(level < 0x7FFF, "a voice let go gets quieter");
    int n = 2;
    for (; spu_read(20 * 16 + LEVEL) && n < 100000; n++)
        samples(1);
    check(n == 8192, "down to 0, 8 of 32768 every other sample");

    voice(5, 0x2000, 0x1000, 0x7F00 | 0x0F, 0);  // the slowest attack
    spu_write(ON, 1 << 5);
    samples(1000);
    check(spu_read(5 * 16 + LEVEL) == 1, "the slowest attack does not move in 1000 samples");

    blocks(0x4000, {4, 0, 0, 0, 0, 0, 0, 3});
    for (int i = 0; i < 24; i++)
        spu_write(i * 16 + PITCH, 0);
    spu_write(IRQ, 0x4050 / 8);
    spu_write(CONTROL, 0xC040);
    voice(0, 0x4000, 0x800);
    spu_write(ON, 1);
    samples(5 * 56 - 1);
    check(!g_interrupts && !(spu_read(STATUS) & 0x40), "no interrupt before its address");
    samples(256);
    check(g_interrupts == 1 && spu_read(STATUS) & 0x40, "one within 256 samples after it");
    samples(8 * 56 * 3);
    check(g_interrupts == 1, "and no other till the game has switched it off and on");
    spu_write(CONTROL, 0xC000);
    check(!(spu_read(STATUS) & 0x40), "off clears the flag");
    spu_write(CONTROL, 0xC040);
    samples(8 * 56 + 256);
    check(g_interrupts == 2, "on again it comes with the next round");
    spu_write(CONTROL, 0xC000);

    spu_write(TO, 0x7000 / 8);
    spu_write(FIFO, 0x1234), spu_write(FIFO, 0x5678);
    check(!memcmp(g_sound_ram + 0x7000, "\x34\x12\x78\x56", 4), "words written one by one land in the sound memory");
    for (int i = 0; i < 64; i++)
        g_ram[0x100 + i] = (u8)(i * 7 + 1);
    spu_write(TO, 0x7100 / 8);
    spu_dma(0x80000100, 16, true);
    spu_write(TO, 0x7100 / 8);
    spu_dma(0x80000200, 16, false);
    check(!memcmp(g_ram + 0x100, g_ram + 0x200, 64) && !memcmp(g_ram + 0x100, g_sound_ram + 0x7100, 64), "a transfer there and back");

    // the interrupt from the middle of a block, and from what passes on its way into the memory
    auto told = [](u32 address, auto what) {
        spu_write(CONTROL, 0xC000), spu_write(IRQ, address / 8), spu_write(CONTROL, 0xC040);
        int before = g_interrupts;
        what();
        samples(300);
        return g_interrupts - before;
    };
    spu_write(PITCH, 0);
    told(0x4058, [] {
        voice(0, 0x4000, 0x800), spu_write(ON, 1), samples(5 * 56 + 27);
        check(!(spu_read(STATUS) & 0x40), "an address in the middle of a block is not its start");
        samples(2);
        check(spu_read(STATUS) & 0x40, "it is reached half way");
    });
    spu_write(PITCH, 0);
    check(told(0x7200, [] { spu_write(TO, 0x7200 / 8), spu_write(FIFO, 1); }) == 1, "a word written there interrupts");
    check(told(0x7220, [] { spu_write(TO, 0x7200 / 8), spu_dma(0x80000100, 16, true); }) == 1, "a transfer over it does");
    check(told(0x7300, [] { spu_write(TO, 0x7200 / 8), spu_dma(0x80000100, 16, true); }) == 0, "one before it does not");
    spu_write(CONTROL, 0xC000);

    blocks(0x2000, {4, 0, 0, 3});
    voice(7, 0x2000, 0x1000, 0x0007, 0x1FC0);         // attack at once, decay to 8/16, then it stays for long
    spu_write(ON, 1 << 7);
    samples(40);
    u32 lower = spu_read(7 * 16 + LEVEL);
    check(lower <= 0x4000 && lower > 0x3000, "the decay ends at the level that was asked for");
    samples(100);
    check(spu_read(7 * 16 + LEVEL) >= lower, "and goes no lower");
    spu_write(7 * 16 + LEVEL, 0x1234);
    check(spu_read(7 * 16 + LEVEL) == 0x1234, "the game may set the level");

    // ---- what is heard
    spu_write(OFF, 0xFFFF), spu_write(OFF + 2, 0xFF);
    for (int i = 0; i < 24; i++)
        spu_write(i * 16 + ADSR2, 0), spu_write(i * 16 + PITCH, 0);
    samples(5000);
    auto heard = [](int n) {                    // the next n samples
        spu_beat(), g_heard.clear(), samples(n), spu_beat();
        return (int)g_heard.size() == n * 2;
    };
    auto most = [](int side, size_t from = 0) {
        int v = 0;
        for (size_t i = from * 2 + side; i < g_heard.size(); i += 2)
            v = std::max(v, std::abs((int)g_heard[i]));
        return v;
    };
    spu_write(MASTER, 0x3FFF), spu_write(MASTER + 2, 0x3FFF);
    check(heard(441) && !most(0) && !most(1), "every sample goes to the host once, and with nothing playing it is silent");
    // a block of 4000h in every sample, a block of the same below 0, round and round: a square wave of 56 samples
    memset(g_sound_ram + 0x5000, 0x44, 32), memset(g_sound_ram + 0x5012, 0xCC, 14);
    g_sound_ram[0x5000] = g_sound_ram[0x5010] = 0, g_sound_ram[0x5001] = 4, g_sound_ram[0x5011] = 3;
    voice(9, 0x5000, 0x1000), spu_write(9 * 16, 0x3FFF), spu_write(9 * 16 + 2, 0x1000);
    spu_write(ON, 1 << 9);
    samples(100);
    heard(560);
    int rises = 0;
    for (size_t i = 2; i < g_heard.size(); i += 2)
        rises += g_heard[i - 2] < 0 && g_heard[i] >= 0;
    check(rises == 10, "a wave of 56 samples comes 10 times in 560");
    check(most(0) > 15800 && most(0) < 16800, "as loud as it was written");
    check(std::abs(most(1) * 4 - most(0)) < 80, "each side by its own volume");
    spu_write(9 * 16 + PITCH, 0x2000), samples(56), heard(560);
    rises = 0;
    for (size_t i = 2; i < g_heard.size(); i += 2)
        rises += g_heard[i - 2] < 0 && g_heard[i] >= 0;
    check(rises == 20, "at twice the pitch twice as often");
    spu_write(MASTER, 0x1FFF), heard(200);
    check(most(0) > 7900 && most(0) < 8400, "the master volume halves it");
    spu_write(MASTER, 0x3FFF);
    spu_write(CONTROL, 0x8000), heard(200);
    check(!most(0) && !most(1), "muted it is silent");
    spu_write(9 * 16, 0x8000 | 0x2000 | 0x28), spu_write(CONTROL, 0xC000), samples(20000), heard(200);
    check(most(0) == 0, "a volume may slide down to nothing");
    // the reverb: the hall of Sony's library
    static const uint16_t hall[32] = {0x01A5, 0x0139, 0x6000, 0x5000, 0x4C00, 0xB800, 0xBC00, 0xC000, 0x6000, 0x5C00, 0x15BA, 0x11BB, 0x14C2, 0x10BD,
        0x11BC, 0x0DC1, 0x11C0, 0x0DC3, 0x0DC0, 0x09C1, 0x0BC4, 0x07C1, 0x0A00, 0x06CD, 0x09C2, 0x05C1, 0x05C0, 0x041A, 0x0274, 0x013A, 0x8000, 0x8000};
    for (int i = 0; i < 32; i++)
        spu_write(0x1C0 + i * 2, hall[i]);
    spu_write(0x1A2, (0x80000 - 0xADE0) / 8), spu_write(0x184, 0x3FFF), spu_write(0x186, 0x3FFF);
    for (int with = 0; with < 2; with++) {
        spu_write(0x198, with << 9), spu_write(CONTROL, 0xC080);
        voice(9, 0x5000, 0x1000), spu_write(9 * 16, 0x3FFF), spu_write(9 * 16 + 2, 0x3FFF), spu_write(ON, 1 << 9);
        samples(2000), spu_write(OFF, 1 << 9), samples(200);
        heard(4000);
        int near = most(0);
        samples(300000), heard(1000);
        if (with)
            check(near > 200 && most(0) < near / 20, "with the reverb it rings on and dies away");
        else
            check(!near, "a voice that is not sent there has no reverb");
    }
    spu_write(CONTROL, 0xC000);

    voice(8, 0x2000, 0x1000, 0x000F, 0x20 | 10);                 // release: slower and slower
    spu_write(ON, 1 << 8);
    samples(10);
    spu_write(OFF, 1 << 8);
    int half = 0, quarter = 0;
    for (; spu_read(8 * 16 + LEVEL) > 0x4000; half++) samples(1);
    for (; spu_read(8 * 16 + LEVEL) > 0x2000; quarter++) samples(1);
    check(half > 100 && quarter > half * 8 / 10 && quarter < half * 12 / 10, "an exponential release takes as long for each half");

    blocks(0x3000, {0, 1 | 2, 0, 3});
    voice(9, 0x3000, 0x1000);
    spu_write(ON, 1 << 9);
    spu_write(9 * 16 + REPEAT, 0x3020 / 8);
    samples(3 * 28 + 5);
    check(spu_read(9 * 16 + REPEAT) == 0x3020 / 8 && spu_read(9 * 16 + LEVEL), "the game may say where the loop goes back to");
    printf("%d failures\n", g_failures);
    return g_failures != 0;
}
