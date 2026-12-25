// The port's own libetc (interrupts, the screen's beat), pad driver and start of the memory card.
#include <chrono>

#include "addresses.h"
#include "events.h"
#include "gte.h"
#include "pace.h"
#include "port.h"
#include "spu.h"

void gpu_show();
bool gpu_new_picture();
void N_Picture(Ctx &c);
enum class Drew { USUAL, KEPT, STOPPED, NOTHING };
Drew race_drew();                                // what the last call of it did
bool race_kept();                               // the picture on the screen is one that g_fast shows by itself

namespace {
constexpr u32 PAD_BUFFER[2] = {at(0x80130368), at(0x8013038A)};     // what EA's driver fills: status, kind, 2 bytes of buttons, 4 of sticks
constexpr u32 VSYNC_COUNT = at(0x8010DF30);                     // libetc's own count of the screen's beats
constexpr u32 STEERING[2] = {at(0x800FA550), at(0x800FA580)};        // what steers left, for each player
constexpr u16 ARROW_LEFT = 0x0080, ARROW_RIGHT = 0x0020;
u32 g_irq[11];          // the handlers: 0 the screen's beat, 6 root counter 2, 9 sound
u32 g_dma[7];           // 1 movie decoder, 2 GPU, 3 disc, 4 sound
bool g_pads;
u32 g_race_beat = 0u - 1000;                    // when the race's loop last went round
bool g_half;                                    // the middle of this beat has been
u64 g_beat_time;                                // when it began
double g_moment;                                // port_moment()
double g_refresh;                               // g_refresh_beats as it was at the last beat of a race that uses it, else 0
unsigned g_turns;                               // so many pictures there was time for since it does
Keeping g_keeping;

bool in_race() { return LW(VSYNC_COUNT) - g_race_beat < 30; }
unsigned halves() { return LW(VSYNC_COUNT) * 2 + g_half; }
u64 next_turn() { return (u64)(g_refresh * g_keeping.every() * (double)VBLANK_CYCLES + 0.5); }

void read_pads()
{
    for (int port = 0; port < 2; port++) {
        HostPad pad = {};
        if (g_pads)
            host_pad(port, pad);
        u32 at = PAD_BUFFER[port];
        if (!pad.connected) {
            SB(at, 0xFF);
            continue;
        }
        u32 buttons = ~pad.buttons;
        u32 bytes[8] = {0, 0x73, buttons, buttons >> 8, pad.right_x, pad.right_y, pad.left_x, pad.left_y};
        // With an analog pad all of the game's settings steer by a stick, and only by it. The arrows push the one that steers, as far as it
        // goes. Only in a race: the menus' screen for the controls takes a stick for what the player wants to use.
        u32 steering = LW(STEERING[port]);      // axis << 24 | ... | 1
        if (in_race() && (steering & 0xFF) == 1) {
            u32 &stick = bytes[4 + (steering >> 24 & 3)];
            if ((pad.buttons & (ARROW_LEFT | ARROW_RIGHT)) && stick > 0x60 && stick < 0xA0)
                stick = pad.buttons & ARROW_LEFT ? 0 : 0xFF;
        }
        for (int i = 0; i < 8; i++)
            SB(at + i, bytes[i]);
    }
}
}

double port_moment() { return g_moment; }
double port_seconds()
{
    if (ev_fixed())
        return (double)ev_now() / (double)CPU_HZ;
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool port_racing() { return in_race() && !LW(at(0x801083D4)); }

void sys_vblank(Ctx &c)
{
    spu_beat();
    read_pads();
    SW(VSYNC_COUNT, LW(VSYNC_COUNT) + 1);
    g_half = false;
    g_beat_time = ev_now();
    const double refresh = gte_fine && in_race() ? g_refresh_beats.load() : 0;
    if ((refresh > 0) != (g_refresh > 0))
        ev_cancel(EV_HALF), g_keeping.restart();
    g_refresh = refresh;
    if (refresh > 0) {
        if (!ev_waits_for(EV_HALF))
            ev_schedule_after(EV_HALF, next_turn());
    } else {
        g_moment = halves();
        if (g_picture_halves == 1 && in_race())
            ev_schedule_after(EV_HALF, VBLANK_CYCLES / 2);
    }
    ev_interrupt(c, g_irq[0]);
    // Showing waits for the phone's screen, and that time is lost to the game. So of the beats it catches up with only the last one is
    // shown, and none while it is still at work on a picture: where a show takes longer than a beat the game would get no time at all.
    // The race turns to a new picture each time it draws. The rest of the game does not always: there the beats with time to spare are shown
    // too, and every fourth in any case.
    static int left_out;
    if (race_kept() && in_race())
        return;
    if ((g_refresh > 0 && !g_fast) || ev_late())
        return;
    bool rested = ev_rested();
    if (gpu_new_picture() || ev_fixed() || (!in_race() && (rested || ++left_out == 4))) {
        left_out = 0;
        gpu_show();
    }
}
// Between two beats only a race has something new to show. The game itself knows nothing of this time.
void sys_half(Ctx &)
{
    if (g_refresh > 0) {
        g_moment = LW(VSYNC_COUNT) * 2.0 + (double)(ev_now() - g_beat_time) * 2 / (double)VBLANK_CYCLES;
        g_turns++;
        ev_schedule_after(EV_HALF, next_turn());
    } else {
        g_half = true;
        g_moment = halves();
    }
    if (g_fast) {
        if (g_refresh_alone && race_kept())
            g_refresh_alone(port_seconds());
        return;
    }
    if (!ev_late() && (gpu_new_picture() || ev_fixed()))
        gpu_show();
}
void sys_timer2(Ctx &c)
{
    spu_beat();
    ev_interrupt(c, g_irq[6]);
}
void sound_dma_done(Ctx &c) { ev_interrupt(c, g_dma[4]); }
void sound_interrupt(Ctx &c) { ev_interrupt(c, g_irq[9]); }

// VSync(n): n < 0 the count of beats, 1 the time since the last one in lines, else waits for a beat (n of them)
void N_VSync(Ctx &c)
{
    s32 mode = (s32)c.r[4];
    if (mode < 0) {
        c.r[2] = LW(VSYNC_COUNT);
        return;
    }
    if (mode != 1)
        for (u32 end = LW(VSYNC_COUNT) + (mode ? mode : 1); (s32)(LW(VSYNC_COUNT) - end) < 0;)
            ev_wait(c);
    c.r[2] = 0;
}

void N_ResetCallback(Ctx &c) { c.r[2] = 0; }

void N_InterruptCallback(Ctx &c)
{
    u32 irq = c.r[4];
    if (irq >= 11)
        psx_fatal(&c, "handler for interrupt %u", irq);
    c.r[2] = g_irq[irq];
    g_irq[irq] = c.r[5];
}
void N_DMACallback(Ctx &c)
{
    u32 channel = c.r[4];
    if (channel >= 7)
        psx_fatal(&c, "handler for DMA channel %u", channel);
    c.r[2] = g_dma[channel];
    g_dma[channel] = c.r[5];
}

// Root counters by their events' numbers, F2000000h on; 3 is the screen's beat.
void N_SetRCnt(Ctx &c)
{
    u32 counter = c.r[4] & 0xFFFF;
    if (counter == 2)
        ev_timer2(c.r[5] & 0xFFFF);
    else if (counter != 3)
        psx_fatal(&c, "root counter %u", counter);
    c.r[2] = counter < 3;
}
void N_StartRCnt(Ctx &c) { c.r[2] = (c.r[4] & 0xFFFF) < 3; }

// Sony's patches of the console's kernel, for pads and cards and for the GTE: there is no kernel
void N_KernelPadPatch(Ctx &) {}
void N_KernelGtePatch(Ctx &) {}

void N_PadInit(Ctx &) { g_pads = true; read_pads(); }
void N_PadStart(Ctx &c) { g_pads = true; c.r[2] = 1; }
void N_PadStop(Ctx &) { g_pads = false; }

void N_CardInit(Ctx &) {}
void N_CardStart(Ctx &c) { c.r[2] = 1; }
void N_CardAuto(Ctx &) {}

// The menus' wait for the last picture to be on the screen, the same as the game's own, only asleep. 61 beats are the most it waits.
void N_WaitFlip(Ctx &c)
{
    constexpr u32 FLIP_ASKED = at(0x80126884), BEAT = at(0x80126A20), FLIPPED = at(0x80126A24), BEATS = at(0x80126A28);
    constexpr u32 AFTER_DRAWING = at(0x8012687C), AT_BEAT = at(0x80126880);     // the display settings that wait for one or the other
    bool wait_beat = !LW(FLIP_ASKED);
    for (u32 start = LW(BEATS); !wait_beat && !LW(FLIPPED) && LW(BEATS) - start < 61;) {
        if (LW(AFTER_DRAWING)) {                // all is drawn, and nobody has said so
            SW(AT_BEAT, LW(AFTER_DRAWING));
            SW(AFTER_DRAWING, 0);
            wait_beat = true;
        } else {
            ev_wait(c);
        }
    }
    if (wait_beat)
        for (SW(BEAT, 0); !LW(BEAT);)
            ev_wait(c);
    SW(FLIP_ASKED, 0);
}

// Waits for a number of 128 Hz ticks
void N_Delay(Ctx &c)
{
    constexpr u32 TICKS = at(0x80126A10);
    for (u32 end = LW(TICKS) + c.r[4]; (s32)(LW(TICKS) - end) < 0;)
        ev_wait(c);
}

// After a picture of the race: the next one is for a later time.
void picture_done(Ctx &c)
{
    static u32 last, last_turn;
    if (g_fast) {
        const Drew drew = race_drew();
        const u32 pause = drew == Drew::USUAL ? 2 : drew == Drew::STOPPED ? 4 : 0;
        while (halves() - last < pause)
            ev_wait(c);
        last = halves();
        return;
    }
    if ((g_refresh > 0 ? g_turns != last_turn : halves() != last) && gpu_new_picture() && !ev_fixed())
        gpu_show();                             // its time came while it was being drawn: now, or the next one would replace it
    while (g_refresh > 0 ? g_turns == last_turn : halves() - last < g_picture_halves)       // fewer pictures: the race catches up with its steps by itself
        ev_wait(c);
    if (g_refresh > 0 && !ev_fixed()) {         // that clock says nothing of how long the work takes
        const unsigned every = g_keeping.every();
        g_keeping.picture(g_turns - last_turn, 60 / g_refresh);
        if (every != g_keeping.every())
            port_log("%.0f pictures a second", 60 / g_refresh / g_keeping.every());
    }
    last = halves(), last_turn = g_turns;
}

// EA's scheduler. The race's loop calls it first in each round, and loops that wait for the disc or for a sound call it all the time: the
// place to sleep. The game itself went round as fast as it could. It is also called once in the middle of work, so the caller decides.
void T_Service(Ctx &c);
void N_Service(Ctx &c)
{
    constexpr u32 NO_STEP_DUE = at(0x80125FEC), TICKS = at(0x80126A14), SERVED = at(0x801269BC);
    switch (c.r[31]) {
    case at(0x8009C590):                            // the race
        g_race_beat = LW(VSYNC_COUNT);
        if (!LW(NO_STEP_DUE)) {                 // a picture was drawn, in the pause too
            picture_done(c);
        } else if ((g_picture_halves == 1 || g_refresh > 0) && gte_fine && !g_fast) {
            // Of its 64 steps a second none is due yet, and the game drew nothing. But N_Picture() has the cars and the cameras between
            // two steps, and there they are somewhere else already.
            c.r[4] = 0;
            N_Picture(c);
            c.r[4] = 0, c.r[31] = at(0x8009C590);
            picture_done(c);
        } else {
            ev_wait(c);
        }
        break;
    case at(0x80018C1C): case at(0x80018CAC): case at(0x80019348): case at(0x80019420): case at(0x8002DA78): case at(0x8003F46C): case at(0x8008B2B4): case at(0x8008B32C):
    case at(0x800964B4): case at(0x800A43F8): case at(0x800A4444): case at(0x800DB494): case at(0x800DB4CC): case at(0x800DB4DC):   // a file
    case at(0x80065128): case at(0x800651F0): case at(0x800A0BC4): case at(0x800EA334): case at(0x800EF854):                   // the end of a sound
    case at(0x800E5C28):                                                                                      // a time
        if (LW(TICKS) == LW(SERVED) && ev_may_wait())
            ev_wait(c);
    }
    T_Service(c);
}

// Is a transfer to the sound memory done? The music's service, called by the 128 Hz timer, waits for that in a loop if the music has nearly
// run out. On the PS1 the end of the transfer interrupts it there; here no event comes in a handler, so the end is told now.
void T_SoundSent(Ctx &c);
void N_SoundSent(Ctx &c)
{
    if (c.r[31] == at(0x800F38B8) && !ev_may_wait() && ev_waits_for(EV_SOUND_DMA)) {
        ev_cancel(EV_SOUND_DMA);
        sound_dma_done(c);
    }
    T_SoundSent(c);
}
