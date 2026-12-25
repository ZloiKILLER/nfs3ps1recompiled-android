// The game's time and what happens in it: the screen's beat, the 128 Hz timer, the ends of transfers. On the PS1 they are interrupts;
// here psx_poll() calls their handlers on the game's own thread, one after another, in the order of their times.
#pragma once
#include "psx.h"

constexpr u64 CPU_HZ = 33868800;                // the unit of the game's time: a cycle of the PS1's processor
constexpr u64 VBLANK_CYCLES = 565045;           // 59.94 Hz

enum Event {
    EV_VBLANK, EV_TIMER2,                       // these two come again by themselves
    EV_HALF,                                    // the middle of a beat, for 120 pictures a second; or the next refresh of the screen
    EV_DRAW_DONE, EV_SECTOR, EV_SOUND_DMA, EV_SOUND, EV_CARD,
    EV_COUNT
};

// The real time of a beat is not quite the PS1's 16.683 ms: today's screens have 60 Hz or a little more, and a beat that does not fit makes some
// pictures stay longer than others. So the game's time goes by up to a hundredth faster or slower, as ev_set_beat() says (see pace.h).
constexpr u64 BEAT_NS = 16666667;
// Nanoseconds and cycles, with a beat of so many ns; in two steps, as the plain product would not fit after some hours
inline u64 ev_cycles(u64 ns, u64 beat) { return ns / beat * VBLANK_CYCLES + ns % beat * VBLANK_CYCLES / beat; }
inline u64 ev_ns(u64 cycles, u64 beat) { return cycles / VBLANK_CYCLES * beat + cycles % VBLANK_CYCLES * beat / VBLANK_CYCLES; }

void ev_start(bool fixed_clock);
void ev_set_beat(u64 ns);                       // from now on; the game's time does not jump
double ev_speed();                              // of the game's time against that of a PS1, about 1
u64 ev_now();                                   // in a handler: the time of its event. Late or not, what it sees and starts is as on time
u64 ev_running();                               // goes on in a handler too: for what looks at a counter till it changes
bool ev_waits_for(Event e);
void ev_schedule(Event e, u64 cycles);          // from now on; an event that waits already is moved
void ev_schedule_after(Event e, u64 cycles);    // from the time of the event that is being handled: keeps a series in step
void ev_cancel(Event e);
void ev_timer2(u32 target);                     // root counter 2 counts eighths of the clock up to it
void ev_interrupt(Ctx &c, u32 handler, u32 a0 = 0);     // the game's handler with registers and a stack of its own
bool ev_late();                                 // in the handler of a beat or of its middle: the next one is due already
bool ev_fixed();                                // the clock of the checks on the PC, which goes by the program's steps
bool ev_rested();                               // the game has had time to spare since the last call
bool ev_may_wait();                             // not in a handler or a critical section, where no event can come
void ev_wait(Ctx &c);                           // nothing to do till the next event: sleeps, then handles it
void ev_mask(bool shut);                        // the same by the processor's status register
bool ev_enter_critical();                       // true if events were let in before
void ev_leave_critical();

// What happens at each event.
void sys_vblank(Ctx &c);
void sys_timer2(Ctx &c);
void sys_half(Ctx &c);
void sys_card(Ctx &c);
void gpu_draw_done(Ctx &c);
void disc_sector(Ctx &c);
void sound_dma_done(Ctx &c);
void sys_sound(Ctx &c);                         // the sound chip may have an interrupt
void sound_interrupt(Ctx &c);                   // the game's handler of it
