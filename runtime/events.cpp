#include "addresses.h"
#include "events.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "port.h"

std::atomic<int> g_due;

namespace {
constexpr u64 NEVER = ~0ull;
constexpr u64 LONGEST_LAG = CPU_HZ / 4;         // what the game may have to catch up; time beyond it is lost
constexpr u64 POLL_CYCLES = 40;                 // with the fixed clock a look at the events takes this long
constexpr u32 HANDLER_STACK = at(0x8010DE8C);       // libetc's own stack for handlers; the game's may be in the scratchpad

u64 g_time[EV_COUNT];
u64 g_next = NEVER;                             // the earliest of them
u64 g_handled;                                  // the time of the event being handled
u64 g_timer2_cycles = CPU_HZ / 128;
bool g_busy;                                    // in a handler
bool g_critical, g_masked;                      // events are shut out by a system call, by the status register
bool g_rested;                                  // see ev_rested()
bool g_fixed;
u64 g_fixed_now;

// The clock and the thread that sets g_due when the next event's time has come.
std::mutex g_lock;
std::condition_variable g_wake;
u64 g_alarm = NEVER;
int g_paused;
using Clock = std::chrono::steady_clock;
Clock::time_point g_start;                      // when the game's time was g_start_time; moved on by a pause or a long lag
u64 g_start_time;
u64 g_beat = BEAT_NS;                           // how long one is in real time
Clock::time_point g_pause_start;

// These under g_lock. A time before g_start is taken for g_start.
std::chrono::nanoseconds real(u64 cycles) { return std::chrono::nanoseconds(ev_ns(cycles, g_beat)); }
Clock::time_point moment(u64 t) { return t <= g_start_time ? g_start : g_start + real(t - g_start_time) + std::chrono::nanoseconds(1); }
u64 clock_at(Clock::time_point at)
{
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(at - g_start).count();
    return g_start_time + (ns > 0 ? ev_cycles((u64)ns, g_beat) : 0);
}
u64 clock_now() { return clock_at(g_paused ? g_pause_start : Clock::now()); }

void alarm_thread()
{
    std::unique_lock<std::mutex> hold(g_lock);
    for (;;) {
        if (g_paused || g_alarm == NEVER) {
            g_wake.wait(hold);
        } else if (clock_now() >= g_alarm) {
            g_alarm = NEVER;
            g_due.store(1, std::memory_order_relaxed);
            g_wake.notify_all();
        } else {
            g_wake.wait_until(hold, moment(g_alarm));
        }
    }
}

// The first event is another one now.
void set_next()
{
    g_next = NEVER;
    for (u64 t : g_time)
        g_next = t < g_next ? t : g_next;
    if (g_fixed)
        return;
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_alarm != g_next) {
        g_alarm = g_next;
        g_wake.notify_all();
    }
}

void handle(Ctx &c, Event e)
{
    switch (e) {
    case EV_VBLANK: return sys_vblank(c);
    case EV_TIMER2: return sys_timer2(c);
    case EV_HALF: return sys_half(c);
    case EV_DRAW_DONE: return gpu_draw_done(c);
    case EV_SECTOR: return disc_sector(c);
    case EV_SOUND_DMA: return sound_dma_done(c);
    case EV_SOUND: return sys_sound(c);
    case EV_CARD: return sys_card(c);
    case EV_COUNT: break;
    }
}

void handle_all(Ctx &c, u64 now)
{
    g_busy = true;
    while (g_next <= now) {
        int e = 0;
        while (g_time[e] != g_next)
            e++;
        g_handled = g_next;
        g_time[e] = e == EV_VBLANK ? g_handled + VBLANK_CYCLES : e == EV_TIMER2 ? g_handled + g_timer2_cycles : NEVER;
        handle(c, (Event)e);
        g_next = NEVER;
        for (u64 t : g_time)
            g_next = t < g_next ? t : g_next;
    }
    g_busy = false;
    set_next();
}
}

void ev_start(bool fixed_clock)
{
    g_fixed = fixed_clock;
    for (u64 &t : g_time)
        t = NEVER;
    g_time[EV_VBLANK] = VBLANK_CYCLES;
    g_time[EV_TIMER2] = g_timer2_cycles;
    g_start = Clock::now();
    if (g_fixed)
        g_due = 1;                              // each poll has to be seen, it is what moves the time on
    else
        std::thread(alarm_thread).detach();
    set_next();
}

u64 ev_running()
{
    if (g_fixed)
        return g_fixed_now;
    std::lock_guard<std::mutex> hold(g_lock);
    u64 now = clock_now();
    if (g_next != NEVER && now > g_next + LONGEST_LAG) {        // the program stood still: that time does not count, for nobody
        u64 lost = now - g_next - LONGEST_LAG;
        g_start += real(lost);
        now -= lost;
    }
    return now;
}
u64 ev_now() { return g_busy ? g_handled : ev_running(); }
bool ev_waits_for(Event e) { return g_time[e] != NEVER; }
bool ev_fixed() { return g_fixed; }
bool ev_rested()
{
    bool rested = g_rested;
    g_rested = false;
    return rested;
}
bool ev_late() { return !g_fixed && ev_running() >= (g_time[EV_HALF] < g_time[EV_VBLANK] ? g_time[EV_HALF] : g_time[EV_VBLANK]); }

void ev_schedule(Event e, u64 cycles)
{
    g_time[e] = ev_now() + cycles;
    if (!g_busy)
        set_next();
}
void ev_schedule_after(Event e, u64 cycles)
{
    g_time[e] = g_handled + cycles;
    if (!g_busy)
        set_next();
}
void ev_cancel(Event e)
{
    g_time[e] = NEVER;
    if (!g_busy)
        set_next();
}
void ev_timer2(u32 target)
{
    g_timer2_cycles = (target ? target : 0x10000) * 8ull;
    ev_schedule(EV_TIMER2, g_timer2_cycles);
}

void psx_poll(Ctx &c)
{
    if (g_fixed) {
        g_fixed_now += POLL_CYCLES;
        if (g_fixed_now >= g_next && ev_may_wait())
            handle_all(c, g_fixed_now);
        return;
    }
    // Cleared before the clock is read: an alarm that comes after that is not lost. In a handler or a critical section the
    // events wait, and what ends it or the loop in handle_all() looks for them.
    g_due.exchange(0, std::memory_order_acquire);
    if (!ev_may_wait())
        return;
    u64 now = ev_running();
    if (now >= g_next)
        handle_all(c, now);
    else
        set_next();
}

bool ev_may_wait() { return !g_busy && !g_critical && !g_masked; }
void ev_wait(Ctx &c)
{
    if (!ev_may_wait())
        psx_fatal(&c, "a wait where no event can come");
    g_rested = true;
    if (g_fixed) {
        g_fixed_now = g_fixed_now > g_next ? g_fixed_now : g_next;
    } else {
        std::unique_lock<std::mutex> hold(g_lock);
        while (g_paused || clock_now() < g_next)
            if (g_paused)
                g_wake.wait(hold);
            else
                g_wake.wait_until(hold, moment(g_next));
    }
    psx_poll(c);
}

void ev_interrupt(Ctx &c, u32 handler, u32 a0)
{
    if (!handler)
        return;
    static int depth;
    Ctx saved = c;
    c.r[29] = depth++ ? c.r[29] - 64 : HANDLER_STACK;
    c.r[4] = a0;
    c.r[31] = 0;
    psx_call(c, handler);
    depth--;
    c = saved;
}

void ev_mask(bool shut)
{
    g_masked = shut;
    if (!shut)
        g_due.store(1, std::memory_order_relaxed);
}
bool ev_enter_critical()
{
    bool open = !g_critical;
    g_critical = true;
    return open;
}
void ev_leave_critical()
{
    g_critical = false;
    g_due.store(1, std::memory_order_relaxed);  // look at once what has come meanwhile
}

void port_real_clock()
{
    g_fixed = false;
    g_start = Clock::now(), g_start_time = g_fixed_now;
    std::thread(alarm_thread).detach();
    if (!g_busy)
        set_next();
}
void ev_set_beat(u64 ns)
{
    std::lock_guard<std::mutex> hold(g_lock);
    const Clock::time_point now = g_paused ? g_pause_start : Clock::now();
    const u64 time = clock_at(now);
    g_start = now, g_start_time = time;
    g_beat = ns;
    g_wake.notify_all();                        // who waits for a time has to reckon anew
}
double ev_speed()
{
    std::lock_guard<std::mutex> hold(g_lock);    // ev_set_beat() may come from the thread that draws
    return (double)VBLANK_CYCLES / (double)CPU_HZ * 1e9 / (double)g_beat;
}
void port_pause()
{
    std::lock_guard<std::mutex> hold(g_lock);
    if (!g_paused++)
        g_pause_start = Clock::now();
}
void port_resume()
{
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_paused && !--g_paused)
        g_start += Clock::now() - g_pause_start;
    g_wake.notify_all();
}
