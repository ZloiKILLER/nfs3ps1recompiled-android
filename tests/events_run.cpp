// The events of runtime/events.cpp, alone: made-up handlers write down what comes and when. events_run fixed | real
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "events.h"
#include "port.h"

namespace {
std::string g_seen;             // a letter for each event
int g_beats, g_shown, g_failures;
void (*g_in_sector)(Ctx &);
bool g_fixed;

void check(bool good, const char *what)
{
    if (!good)
        g_failures++;
    printf("%s %s\n", good ? "ok  " : "FAIL", what);
}
void poll_for(Ctx &c, u64 cycles)
{
    for (u64 end = ev_running() + cycles; ev_running() < end;)
        psx_poll(c);
}
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

u8 g_ram[0x200000], g_scratch[0x400];
u8 g_extra[EXTRA_SIZE];
void psx_fatal(const Ctx *, const char *text, ...) { printf("fatal: %s\n", text), exit(3); }
void psx_call(Ctx &c, u32 to)
{
    g_seen += to == 0x80012340 && c.r[4] == 7 && c.r[29] != 0x801FFF00 ? 'h' : '?';
    for (u32 &r : c.r)
        r = 0xDEAD;
}
void sys_vblank(Ctx &) { g_beats++, g_shown += !ev_late(); }
void sys_timer2(Ctx &) {}
void sys_half(Ctx &) {}
void sys_card(Ctx &) { g_seen += 'c'; }
void gpu_draw_done(Ctx &) { g_seen += 'd'; }
void disc_sector(Ctx &c) { g_seen += 's'; if (g_in_sector) g_in_sector(c); g_seen += 'S'; }
void sys_sound(Ctx &) {}
void sound_dma_done(Ctx &) { g_seen += 'm'; }

int main(int count, char **args)
{
    g_fixed = count > 1 && !strcmp(args[1], "fixed");
    static Ctx c;
    c.r[29] = 0x801FFF00;
    ev_start(g_fixed);

    ev_schedule(EV_CARD, 30000), ev_schedule(EV_DRAW_DONE, 10000), ev_schedule(EV_SOUND_DMA, 20000);
    check(g_seen.empty(), "nothing comes before a safe point");
    poll_for(c, 60000);
    check(g_seen == "dmc", "events come in the order of their times");

    g_seen.clear();
    check(ev_enter_critical() && !ev_enter_critical(), "a critical section says whether events were let in");
    ev_schedule(EV_SECTOR, 1000);
    poll_for(c, 50000);
    check(g_seen.empty(), "a critical section holds events back");
    ev_leave_critical();
    psx_poll(c);
    check(g_seen == "sS", "and they come right after it");

    g_seen.clear();
    ev_mask(true);
    ev_schedule(EV_SECTOR, 1000);
    poll_for(c, 20000);
    check(g_seen.empty() && !ev_may_wait(), "nor while the status register shuts interrupts out");
    ev_mask(false);
    psx_poll(c);
    check(g_seen == "sS" && ev_may_wait(), "it comes as soon as they are let in");
    g_seen.clear();

    g_in_sector = [](Ctx &c) { ev_schedule(EV_DRAW_DONE, 100); poll_for(c, 20000); };
    ev_schedule(EV_SECTOR, 100);
    poll_for(c, 60000);
    g_in_sector = nullptr;
    check(g_seen == "sSd", "an event during a handler waits for its end and is not lost");

    static u64 due, seen, later;
    due = ev_now() + 5000;
    g_in_sector = [](Ctx &c) { seen = ev_now(); poll_for(c, 30000); later = ev_now(); };
    ev_schedule(EV_SECTOR, 5000);
    poll_for(c, 60000);
    g_in_sector = nullptr;
    check(seen >= due && seen < due + 2000 && later == seen, "in a handler it is the time of its event, however long it works");

    g_seen.clear();
    ev_schedule(EV_CARD, 1000), ev_cancel(EV_CARD);
    poll_for(c, 20000);
    check(g_seen.empty(), "a cancelled event does not come");

    g_seen.clear();
    g_in_sector = [](Ctx &c) { ev_interrupt(c, 0x80012340, 7); };
    c.r[2] = 5, c.hi = 6, c.r[31] = 8;
    ev_schedule(EV_SECTOR, 0);
    poll_for(c, 20000);
    g_in_sector = nullptr;
    check(g_seen == "shS" && c.r[2] == 5 && c.hi == 6 && c.r[31] == 8 && c.r[29] == 0x801FFF00, "a handler leaves the registers alone");

    int before = g_beats;
    u64 start = ev_now();
    while (g_beats < before + 12)
        ev_wait(c);
    u64 took = ev_now() - start;
    check(took > 11 * VBLANK_CYCLES - 60000 && took < 13 * VBLANK_CYCLES, "sleeping through 12 beats takes 12 beats");

    const u64 month = 30ull * 24 * 3600 * 60;
    check(ev_cycles(month * BEAT_NS, BEAT_NS) == month * VBLANK_CYCLES && ev_ns(month * VBLANK_CYCLES, BEAT_NS) == month * BEAT_NS, "the clock goes on for a month");

    if (!g_fixed) {
        // far from any real length, to see it well
        for (u64 beat : {8 * BEAT_NS / 10, 12 * BEAT_NS / 10, BEAT_NS}) {
            u64 at = ev_running();
            ev_set_beat(beat);
            u64 after = ev_running();
            check(after >= at && after < at + VBLANK_CYCLES / 4, "the time does not jump when the beat gets another length");
            // without sleep: Windows wakes a sleeper up to 15 ms late
            before = g_beats, at = ev_running();
            auto from = std::chrono::steady_clock::now();
            poll_for(c, 12 * VBLANK_CYCLES);
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(), due = (double)beat * 12 / 1e6;
            check(std::abs(ms - due) < 1 && (g_beats - before == 12 || g_beats - before == 13), "12 beats take 12 of the new length");
        }

        port_pause();
        u64 stood = ev_now();
        before = g_beats;
        sleep_ms(400);
        psx_poll(c);
        check(ev_now() == stood && g_beats == before, "the time stands in a pause");
        port_resume();
        poll_for(c, VBLANK_CYCLES / 2);
        check(g_beats <= before + 1, "and no beats are caught up after it");

        before = g_beats;
        int shown = g_shown;
        sleep_ms(1500);
        psx_poll(c);
        check(g_beats - before >= 10 && g_beats - before <= 17, "after a long lag only a quarter of a second is caught up");
        check(g_shown - shown == 1, "and of these beats only the last is not late");

        // a loop that only looks at g_due, as translated code does, has to be told
        before = g_beats;
        for (auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(500); g_beats == before && std::chrono::steady_clock::now() < end;)
            if (g_due.load(std::memory_order_relaxed))
                psx_poll(c);
        check(g_beats > before, "the alarm wakes a loop that only looks at g_due");
    }
    printf("%d failures\n", g_failures);
    fflush(stdout);
    _Exit(g_failures != 0);
}
