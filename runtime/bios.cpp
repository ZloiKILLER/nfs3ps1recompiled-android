// The functions of the console's BIOS the game calls, and what little hardware its own code still touches: the sound chip's registers.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "events.h"
#include "memcard.h"
#include "port.h"
#include "spu.h"

void port_log(const char *format, ...)
{
    char line[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    host_log(line);
}

void psx_fatal(const Ctx *c, const char *format, ...)
{
    char what[512], text[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(what, sizeof what, format, args);
    va_end(args);
    snprintf(text, sizeof text, "stopped: %s", what);
    if (c)
        snprintf(text, sizeof text, "stopped: %s; ra=%08X sp=%08X gp=%08X a0=%08X a1=%08X a2=%08X a3=%08X", what, c->r[31], c->r[29], c->r[28],
                 c->r[4], c->r[5], c->r[6], c->r[7]);
    host_stop(text);
}

// ---- hardware ------------------------------------------------------------------
namespace {
constexpr u32 SPU = 0x1F801C00;
u32 g_spu_dma[3];
u32 g_mask, g_dma_control = 0x07654321, g_dma_mask, g_spu_delay;
}

u32 psx_io_read(u32 a, int size)
{
    a &= 0x1FFFFFFF;
    if (a - SPU < 0x400 && size == 2)
        return spu_read(a - SPU);
    switch (a) {
    case 0x1F801014: return g_spu_delay;
    case 0x1F801070: return 0;
    case 0x1F801074: return g_mask;
    case 0x1F8010C0: case 0x1F8010C4: case 0x1F8010C8: return g_spu_dma[(a >> 2) & 3];
    case 0x1F8010F0: return g_dma_control;
    case 0x1F8010F4: return g_dma_mask;
    case 0x1F801110: return (u32)(ev_running() / 2146) & 0xFFFF;        // lines of the picture
    case 0x1F801120: return (u32)(ev_running() / 8) & 0xFFFF;
    }
    psx_fatal(nullptr, "read of %d bytes at %08X", size, a);
}

void psx_io_write(u32 a, u32 v, int size)
{
    a &= 0x1FFFFFFF;
    if (a - SPU < 0x400 && size == 2)
        return spu_write(a - SPU, v);
    switch (a) {
    case 0x1F801014: g_spu_delay = v; return;
    case 0x1F801070: return;
    case 0x1F801074: g_mask = v; return;
    case 0x1F8010C0: case 0x1F8010C4: g_spu_dma[(a >> 2) & 3] = v; return;
    case 0x1F8010C8:                            // a transfer to the sound chip starts; it is over after about 4 cycles a word
        g_spu_dma[2] = v & ~0x01000000u;
        if (v & 0x01000000) {
            u32 words = (g_spu_dma[1] & 0xFFFF) * (g_spu_dma[1] >> 16);
            spu_dma(g_spu_dma[0], words, v & 1);
            ev_schedule(EV_SOUND_DMA, 500 + 4ull * words);
        }
        return;
    case 0x1F8010F0: g_dma_control = v; return;
    case 0x1F8010F4: g_dma_mask = v; return;
    }
    psx_fatal(nullptr, "write of %d bytes at %08X: %08X", size, a, v);
}

// ---- system calls and cop0 -------------------------------------------------------
void psx_syscall(Ctx &c, u32 pc)
{
    if (c.r[4] == 1)
        c.r[2] = ev_enter_critical();
    else if (c.r[4] == 2)
        ev_leave_critical();
    else
        psx_fatal(&c, "system call %u at %08X", c.r[4], pc);
}
void psx_break(Ctx &c, u32 pc) { psx_fatal(&c, "break at %08X", pc); }
// Of the status register the game uses the GTE's switch, and bit 0: its sound queue shuts out interrupts by it, the rest by system calls.
u32 psx_mfc0(Ctx &c, int reg)
{
    if (reg != 12)
        psx_fatal(&c, "read of cop0 register %d", reg);
    return c.cop0[12];
}
void psx_mtc0(Ctx &c, int reg, u32 value)
{
    if (reg != 12)
        psx_fatal(&c, "write of cop0 register %d: %08X", reg, value);
    c.cop0[12] = value;
    ev_mask(!(value & 1));
}
void psx_rfe(Ctx &c) { psx_fatal(&c, "rfe"); }

// ---- BIOS --------------------------------------------------------------------------
namespace {
struct BiosEvent { u32 kind, spec, mode, handler; bool open, enabled, ready; };
BiosEvent g_events[32];
constexpr u32 EVENT_ID = 0xF1000000;
constexpr u32 SOFTWARE_CARD = 0xF4000001, HARDWARE_CARD = 0xF0000011, DONE = 0x4, TIMEOUT = 0x100, NEW_CARD = 0x2000;
u32 g_card_answer, g_card_result;               // the event a card function has promised
u32 g_random;

BiosEvent *event_of(Ctx &c)
{
    u32 i = c.r[4] - EVENT_ID;
    return i < 32 && g_events[i].open ? &g_events[i] : nullptr;
}

void deliver(Ctx &c, u32 kind, u32 spec)
{
    for (BiosEvent &e : g_events)
        if (e.open && e.enabled && e.kind == kind && e.spec == spec) {
            if (e.mode == 0x1000)
                ev_interrupt(c, e.handler);
            else
                e.ready = true;
        }
}

std::string text_at(u32 a)
{
    std::string s;
    while (u32 ch = LB(a++))
        s += (char)ch;
    return s;
}

// printf of the game: its arguments are in a1-a3 and on the stack
std::string print(Ctx &c)
{
    std::string out, format = text_at(c.r[4]);
    int next = 1;
    auto argument = [&] { int i = next++; return i < 4 ? c.r[4 + i] : LW(c.r[29] + 4 * i); };
    for (size_t i = 0; i < format.size(); i++) {
        if (format[i] != '%') {
            out += format[i];
            continue;
        }
        std::string spec = "%";
        while (++i < format.size() && !strchr("diouxXcsp%", format[i]))
            if (format[i] == '*')
                spec += std::to_string((s32)argument());
            else if (format[i] != 'l' && format[i] != 'h')
                spec += format[i];
        if (i >= format.size())
            break;
        char kind = format[i], part[256];
        if (kind == '%') {
            out += '%';
        } else if (kind == 's') {
            snprintf(part, sizeof part, (spec + "s").c_str(), text_at(argument()).c_str());
            out += part;
        } else {
            snprintf(part, sizeof part, (spec + (kind == 'p' ? 'x' : kind)).c_str(), argument());
            out += part;
        }
    }
    while (!out.empty() && out.back() == '\n')
        out.pop_back();
    return out;
}

s32 compare(u32 a, u32 b, u32 n)
{
    for (; n; n--, a++, b++) {
        s32 d = (s32)LB(a) - (s32)LB(b);
        if (d || !LB(a))
            return d;
    }
    return 0;
}
void copy_text(u32 to, u32 from, u32 n)         // strcpy, and strncpy with its zeros at the end
{
    bool end = false;
    for (u32 i = 0; i < n; i++) {
        u32 ch = end ? 0 : LB(from + i);
        SB(to + i, ch);
        if (!ch && n == ~0u)
            return;
        end = end || !ch;
    }
}
u32 length(u32 a)
{
    u32 n = 0;
    while (LB(a + n))
        n++;
    return n;
}

// ---- memory cards (memcard.h). Their functions are done at once; those that the PS1 does aside tell it by an event a moment later.
int slot_of(u32 channel) { return (int)(channel >> 4 & 1); }
void answer(u32 kind, u32 result)
{
    g_card_answer = kind, g_card_result = result;
    ev_schedule(EV_CARD, CPU_HZ / 1000);
}
// "bu00:NAME", the card in the first slot; false for any other device
bool card_path(u32 a, int &slot, std::string &name)
{
    const std::string path = text_at(a);
    const size_t colon = path.find(':');
    if (path.compare(0, 2, "bu") || colon == std::string::npos)
        return false;
    slot = slot_of((u32)strtoul(path.substr(2, colon - 2).c_str(), nullptr, 16));
    name = path.substr(colon + 1);
    return true;
}
std::string g_pattern;                          // of the last search
int g_pattern_slot;
// What a search has found, a DIRENTRY of 28h bytes: name, state, size, next, block
u32 found(u32 to, u32 block)
{
    CardFile f;
    if (!card_find(g_pattern_slot, g_pattern, block, f))
        return 0;
    for (u32 i = 0; i < 20; i++)
        SB(to + i, i < f.name.size() ? (u8)f.name[i] : 0);
    SW(to + 0x14, 0x50), SW(to + 0x18, f.size), SW(to + 0x1C, 0), SW(to + 0x20, f.block);
    return to;
}

void files(Ctx &c, u32 number)
{
    const u32 a0 = c.r[4], a1 = c.r[5], a2 = c.r[6];
    u32 &v0 = c.r[2];
    int slot = 0, other = 0;
    std::string name, new_name;
    std::vector<u8> bytes;
    switch (number) {
    case 0x32:                                                                 // open
        v0 = card_path(a0, slot, name) ? (u32)card_file_open(slot, name, a1) : ~0u;
        return;
    case 0x33: v0 = (u32)card_file_seek((s32)a0, (s32)a1, (s32)a2); return;    // lseek
    case 0x34:                                                                 // read
        bytes.resize(std::min(a2, 0x20000u));
        v0 = (u32)card_file_read((s32)a0, bytes.data(), (u32)bytes.size());
        for (s32 i = 0; i < (s32)v0; i++)
            SB(a1 + (u32)i, bytes[(size_t)i]);
        return;
    case 0x35:                                                                 // write
        bytes.resize(std::min(a2, 0x20000u));
        for (u32 i = 0; i < bytes.size(); i++)
            bytes[i] = (u8)LB(a1 + i);
        v0 = (u32)card_file_write((s32)a0, bytes.data(), (u32)bytes.size());
        return;
    case 0x36: v0 = card_file_close((s32)a0) ? a0 : ~0u; return;               // close
    case 0x41: v0 = card_path(a0, slot, name) && card_format(slot); return;    // format
    case 0x42:                                                                 // firstfile
        v0 = card_path(a0, g_pattern_slot, g_pattern) ? found(a1, 1) : 0;
        return;
    case 0x43: v0 = found(a0, LW(a0 + 0x20) + 1); return;                      // nextfile
    case 0x44:                                                                 // rename
        v0 = card_path(a0, slot, name) && card_path(a1, other, new_name) && slot == other && card_file_rename(slot, name, new_name);
        return;
    case 0x45: v0 = card_path(a0, slot, name) && card_file_delete(slot, name); return;      // erase
    case 0x46: v0 = 0; return;                                                 // undelete: the game never asks for it
    }
}

void bios_a(Ctx &c, u32 number)
{
    u32 a0 = c.r[4], a1 = c.r[5], a2 = c.r[6], &v0 = c.r[2];
    switch (number) {
    case 0x10: v0 = (u32)strtol(text_at(a0).c_str(), nullptr, 10); return;     // atoi
    case 0x15: copy_text(a0 + length(a0), a1, ~0u); v0 = a0; return;           // strcat
    case 0x17: v0 = (u32)compare(a0, a1, ~0u); return;                         // strcmp
    case 0x18: v0 = (u32)compare(a0, a1, a2); return;                          // strncmp
    case 0x19: copy_text(a0, a1, ~0u); v0 = a0; return;                        // strcpy
    case 0x1A: copy_text(a0, a1, a2); v0 = a0; return;                         // strncpy
    case 0x1B: v0 = a0 ? length(a0) : 0; return;                               // strlen
    case 0x1E:                                                                 // strchr
        for (v0 = a0; LB(v0) != (a1 & 0xFF); v0++)
            if (!LB(v0)) {
                v0 = 0;
                return;
            }
        return;
    case 0x24:                                                                 // strstr
        for (v0 = a0; compare(v0, a1, length(a1)); v0++)
            if (!LB(v0)) {
                v0 = 0;
                return;
            }
        return;
    case 0x25: v0 = a0 - 'a' < 26 ? a0 - 32 : a0; return;                      // toupper
    case 0x28: a2 = a1; a1 = 0; [[fallthrough]];                               // bzero
    case 0x2B:                                                                 // memset
        for (u32 i = 0; (s32)i < (s32)a2; i++)
            SB(a0 + i, a1);
        v0 = a0;
        return;
    case 0x2A:                                                                 // memcpy
        for (u32 i = 0; (s32)i < (s32)a2; i++)
            SB(a0 + i, LB(a1 + i));
        v0 = a0;
        return;
    case 0x2E:                                                                 // memchr
        for (u32 i = 0; (s32)i < (s32)a2; i++)
            if (LB(a0 + i) == (a1 & 0xFF)) {
                v0 = a0 + i;
                return;
            }
        v0 = 0;
        return;
    case 0x2F:                                                                 // rand
        g_random = g_random * 0x41C64E6D + 0x3039;
        v0 = g_random >> 16 & 0x7FFF;
        return;
    case 0x30: g_random = a0; return;                                          // srand
    case 0x3F: port_log("game: %s", print(c).c_str()); return;                 // printf
    case 0x39: case 0x44: case 0x49: case 0x70: case 0x71: case 0x72:          // the heap (not used), caches, and starts of devices
        v0 = 0;
        return;
    case 0xAB: case 0xAC:                                                      // _card_info, _card_load
        switch (card_state(slot_of(a0))) {
        case CARD_NONE: answer(SOFTWARE_CARD, TIMEOUT); break;
        case CARD_BLANK: answer(SOFTWARE_CARD, number == 0xAC ? NEW_CARD : DONE); break;
        case CARD_READY: answer(SOFTWARE_CARD, DONE); break;
        }
        v0 = 1;
        return;
    }
    psx_fatal(&c, "BIOS function A0:%02X", number);
}

void bios_b(Ctx &c, u32 number)
{
    u32 a0 = c.r[4], a1 = c.r[5], &v0 = c.r[2];
    BiosEvent *e = nullptr;
    switch (number) {
    case 0x07: return deliver(c, a0, a1);                                      // DeliverEvent
    case 0x08:                                                                 // OpenEvent
        for (u32 i = 0; i < 32; i++)
            if (!g_events[i].open) {
                g_events[i] = {a0, a1, c.r[6], c.r[7], true, false, false};
                v0 = EVENT_ID + i;
                return;
            }
        v0 = ~0u;
        return;
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
        e = event_of(c);
        v0 = e != nullptr;
        if (!e)
            return;
        if (number == 0x09)
            e->open = false;                                                   // CloseEvent
        else if (number == 0x0C)
            e->enabled = true, e->ready = false;                               // EnableEvent
        else if (number == 0x0D)
            e->enabled = false;                                                // DisableEvent
        else {
            while (number == 0x0A && !e->ready)                                // WaitEvent
                ev_wait(c);
            v0 = e->ready;                                                     // TestEvent
            e->ready = false;
            if (!v0)
                psx_poll(c);                                                   // the game asks again and again
        }
        return;
    case 0x32: case 0x33: case 0x34: case 0x35: case 0x36:
    case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46:
        return files(c, number);
    case 0x38: psx_fatal(&c, "the game has ended itself, exit(%d)", (s32)a0);  // exit
    case 0x3F: port_log("game: %s", text_at(a0).c_str()); return;              // puts
    case 0x4A: case 0x4B: case 0x4C: case 0x50: case 0x5B:                     // the kernel's own card and pad drivers
        v0 = 0;
        return;
    case 0x4E: case 0x4F: {                                                    // _card_write, _card_read (channel, sector, bytes)
        u8 bytes[128] = {};
        const u32 at = c.r[6];
        const bool writes = number == 0x4E;
        for (u32 i = 0; writes && at && i < 128; i++)
            bytes[i] = (u8)LB(at + i);
        // without bytes it only wakes a new card up
        const bool good = writes && !at ? card_state(slot_of(a0)) != CARD_NONE
                          : writes ? card_write_sector(slot_of(a0), a1, bytes) : card_read_sector(slot_of(a0), a1, bytes);
        for (u32 i = 0; !writes && good && i < 128; i++)
            SB(at + i, bytes[i]);
        answer(HARDWARE_CARD, good ? DONE : TIMEOUT);
        v0 = 1;
        return;
    }
    }
    psx_fatal(&c, "BIOS function B0:%02X", number);
}
}

// firstfile() of the Japanese edition (tools/recomp/native_japan.txt)
void N_FirstFile(Ctx &c) { files(c, 0x42); }

void sys_card(Ctx &c) { deliver(c, g_card_answer, g_card_result); }

void psx_bios(Ctx &c, u32 table)
{
    u32 number = c.r[9] & 0xFF;
    if (table == 0xA0)
        return bios_a(c, number);
    if (table == 0xB0)
        return bios_b(c, number);
    if (number == 0x0A) {                       // ChangeClearRCnt
        c.r[2] = 0;
        return;
    }
    psx_fatal(&c, "BIOS function C0:%02X", number);
}
