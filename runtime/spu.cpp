// After psx-spx. The envelope's steps, what a voice does at the end of a block, the decoding, the interpolation and the reverb are from the
// HP2 port's spu2.cpp.
#include "spu.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "events.h"
#include "port.h"

u8 g_sound_ram[0x80000];

namespace {
constexpr u64 SAMPLE = 768;                     // CPU cycles: 33868800 / 44100
constexpr u64 LOOK = 256 * SAMPLE;              // how often to look for the interrupt while the game waits for one
constexpr u32 KEY_ON = 0x188, KEY_OFF = 0x18C, ENDED = 0x19C, IRQ_ADDRESS = 0x1A4, TRANSFER_ADDRESS = 0x1A6, FIFO = 0x1A8, CONTROL = 0x1AA,
              STATUS = 0x1AE, CURRENT_VOLUME = 0x200, MASTER = 0x180, REVERB_OUT = 0x184, MODULATED = 0x190, NOISE = 0x194, TO_REVERB = 0x198,
              REVERB_AREA = 0x1A2, REVERB = 0x1C0;
constexpr u32 IRQ_ON = 0x40, REVERB_ON = 0x80, NOT_MUTE = 0x4000, CHIP_ON = 0x8000;
enum { VOLUME_LEFT, VOLUME_RIGHT, PITCH, START, ADSR1, ADSR2, ENVELOPE, REPEAT };   // a voice's registers

enum Phase { OFF, ATTACK, DECAY, SUSTAIN, RELEASE };
struct Voice {
    u32 block, repeat;                          // bytes
    u32 at;                                     // in the block, 1/4096 of a sample
    Phase phase;
    s32 level;
    u32 tick;
    s32 last, before_last;                      // of the decoder
    s16 decoded[28];
    s16 history[4];                             // the newest last
    s32 out;                                    // the newest sample, after the envelope
};
// A volume register: a value, or a slide
struct Volume { s32 level; u32 tick; };

u16 g_reg[0x200];
Voice g_voice[24];
u32 g_ended;
u32 g_transfer;
bool g_irq;                                     // the chip's flag; stays till the game switches the interrupt off
bool g_irq_told, g_looking;
u64 g_time;                                     // of the last sample
Volume g_volume[24][2], g_master[2];
s32 g_noise_timer;
u16 g_noise = 1;
u32 g_reverb_at;                                // bytes from the start of its area
bool g_reverb_turn;                             // it works at half the rate
s32 g_reverb_in[2], g_reverb_out[2], g_reverb_before[2];

s16 g_mix[512 * 2];                             // on its way to the host
int g_mixed;                                    // pairs

const s16 GAUSS[512] = {
#include "spu_gauss.inc"
};

u32 pair_of(u32 reg) { return g_reg[reg / 2] | (u32)g_reg[reg / 2 + 1] << 16; }
s16 cut(s32 v) { return (s16)std::clamp(v, -32768, 32767); }

void touch(u32 address)
{
    if (!g_irq && (g_reg[CONTROL / 2] & (IRQ_ON | CHIP_ON)) == (IRQ_ON | CHIP_ON) && (address & 0x7FFF8) == g_reg[IRQ_ADDRESS / 2] * 8u) {
        g_irq = true;
        g_irq_told = false;
        ev_schedule(EV_SOUND, 0);
    }
}

void enter_block(Voice &v)
{
    if (g_sound_ram[v.block + 1] & 4)
        v.repeat = v.block;
    touch(v.block);
    if (v.phase == OFF)
        return;                                 // it reads on, but nobody hears it
    static const int K0[5] = {0, 60, 115, 98, 122}, K1[5] = {0, 0, -52, -55, -60};
    const u8 *b = g_sound_ram + v.block;
    int shift = b[0] & 15, filter = std::min(b[0] >> 4, 4);
    if (shift > 12)
        shift = 9;
    for (int i = 0; i < 28; i++) {
        s32 x = (s16)((b[2 + i / 2] >> (i & 1) * 4 & 15) << 12) >> shift;
        x = cut(x + ((v.last * K0[filter] + v.before_last * K1[filter]) >> 6));
        v.before_last = v.last;
        v.last = x;
        v.decoded[i] = (s16)x;
    }
}

void end_block(int n)
{
    Voice &v = g_voice[n];
    u8 flags = g_sound_ram[v.block + 1];
    if (flags & 1) {
        g_ended |= 1u << n;
        v.block = v.repeat;
        if (!(flags & 2))
            v.phase = OFF, v.level = 0;
    } else {
        v.block = (v.block + 16) & 0x7FFF0;
    }
    enter_block(v);
}

// rate: shift << 2 | step
s32 step_of(s32 level, u32 &tick, int rate, bool down, bool exponential)
{
    int shift = rate >> 2, step = down ? -8 + (rate & 3) : 7 - (rate & 3);
    u32 wait = 1u << std::max(0, shift - 11);
    step *= 1 << std::max(0, 11 - shift);
    if (exponential && !down && level > 0x6000)
        wait *= 4;
    if (exponential && down)
        step = step * level >> 15;
    if (++tick < wait)
        return level;
    tick = 0;
    return std::clamp(level + step, 0, 0x7FFF);
}
void envelope_step(Voice &v, int rate, bool down, bool exponential) { v.level = step_of(v.level, v.tick, rate, down, exponential); }

// bit 15: a slide; 14 exponential, 13 down, 12 of the negative side
s32 volume(Volume &v, u16 reg)
{
    if (!(reg & 0x8000))
        return v.level = (s16)(reg << 1);
    s32 size = step_of(std::min(std::abs(v.level), 0x7FFF), v.tick, reg & 0x7F, reg >> 13 & 1, reg >> 14 & 1);
    return v.level = reg & 0x1000 ? -size : size;
}

void envelope(Voice &v, const u16 *reg)
{
    u32 a = reg[ADSR1], b = reg[ADSR2];
    switch (v.phase) {
    case OFF: break;
    case ATTACK:
        envelope_step(v, a >> 8 & 0x7F, false, a >> 15);
        if (v.level == 0x7FFF)
            v.phase = DECAY;
        break;
    case DECAY:
        envelope_step(v, (a >> 4 & 15) * 4, true, true);
        if (v.level <= (s32)((a & 15) + 1) << 11)
            v.phase = SUSTAIN;
        break;
    case SUSTAIN: envelope_step(v, b >> 6 & 0x7F, b >> 14 & 1, b >> 15); break;
    case RELEASE:
        envelope_step(v, (b & 31) * 4, true, b >> 5 & 1);
        if (!v.level)
            v.phase = OFF;
        break;
    }
}

// The reverb, a step for two samples: comb filters and two all-pass filters over the end of the sound memory, all offsets in units of 8 bytes
enum { D_APF1, D_APF2, V_IIR, V_COMB1, V_COMB2, V_COMB3, V_COMB4, V_WALL, V_APF1, V_APF2, L_SAME, R_SAME, L_COMB1, R_COMB1, L_COMB2, R_COMB2,
       FROM_L_SAME, FROM_R_SAME, L_DIFF, R_DIFF, L_COMB3, R_COMB3, L_COMB4, R_COMB4, FROM_L_DIFF, FROM_R_DIFF, L_APF1, R_APF1, L_APF2, R_APF2,
       V_LEFT_IN, V_RIGHT_IN };
void reverb_step(const s32 in[2], s32 out[2])
{
    const u16 *reg = g_reg + REVERB / 2;
    const u32 area = g_reg[REVERB_AREA / 2] * 8u, size = sizeof g_sound_ram - area;     // at the least 8 bytes
    if (g_reverb_at >= size)
        g_reverb_at = 0;
    auto place = [&](s32 offset) {
        s64 at = ((s64)g_reverb_at + offset) % size;
        return g_sound_ram + area + (at < 0 ? at + size : at);
    };
    auto get = [&](s32 offset) { s16 v; memcpy(&v, place(offset), 2); return (s32)v; };
    auto put = [&](s32 offset, s32 value) { s16 v = cut(value); memcpy(place(offset), &v, 2); };
    auto times = [&](s32 v, int r) { return v * (s16)reg[r] >> 15; };
    auto wall = [&](int to, int from, s32 v) {
        s32 old = get(reg[to] * 8 - 2);
        put(reg[to] * 8, times(cut(v + times(get(reg[from] * 8), V_WALL) - old), V_IIR) + old);
    };
    const s32 left = times(in[0], V_LEFT_IN), right = times(in[1], V_RIGHT_IN);
    wall(L_SAME, FROM_L_SAME, left);
    wall(R_SAME, FROM_R_SAME, right);
    wall(L_DIFF, FROM_R_DIFF, left);
    wall(R_DIFF, FROM_L_DIFF, right);
    for (int side = 0; side < 2; side++) {      // the registers of the right are next to those of the left
        s32 v = times(get(reg[L_COMB1 + side] * 8), V_COMB1) + times(get(reg[L_COMB2 + side] * 8), V_COMB2) +
                times(get(reg[L_COMB3 + side] * 8), V_COMB3) + times(get(reg[L_COMB4 + side] * 8), V_COMB4);
        for (int pass = 0; pass < 2; pass++) {
            const s32 at = reg[L_APF1 + pass * 2 + side] * 8, back = get(at - reg[D_APF1 + pass] * 8);
            v = cut(v - times(back, V_APF1 + pass));
            put(at, v);
            v = times(v, V_APF1 + pass) + back;
        }
        out[side] = cut(v);
    }
    g_reverb_at = (g_reverb_at + 2) % size;
}

void noise_step()
{
    const int clock = g_reg[CONTROL / 2] >> 8 & 0x3F;
    g_noise_timer -= (clock & 3) + 4;
    if (g_noise_timer >= 0)
        return;
    g_noise = (u16)(g_noise * 2 + ((g_noise >> 15 ^ g_noise >> 12 ^ g_noise >> 11 ^ g_noise >> 10 ^ 1) & 1));
    for (int i = 0; i < 2 && g_noise_timer < 0; i++)
        g_noise_timer += 0x20000 >> (clock >> 2);
}

s32 interpolated(const Voice &v)
{
    const int i = v.at >> 4 & 0xFF;
    return cut((GAUSS[0xFF - i] * v.history[0] >> 15) + (GAUSS[0x1FF - i] * v.history[1] >> 15) + (GAUSS[0x100 + i] * v.history[2] >> 15) +
               (GAUSS[i] * v.history[3] >> 15));
}

// A movie's sound, from 37800 to 44100 samples a second
std::deque<s16> g_movie;
u32 g_movie_at;                                 // on the way from its first pair to the second, in 44100ths

void movie_sample(s32 *out)
{
    if (g_movie.size() < 4)
        return;
    for (size_t side = 0; side < 2; side++)
        out[side] = g_movie[side] + (g_movie[2 + side] - g_movie[side]) * (s32)(g_movie_at / 100) / 441;
    if ((g_movie_at += 37800) >= 44100) {
        g_movie_at -= 44100;
        g_movie.pop_front(), g_movie.pop_front();
    }
}

void sample()
{
    const u32 modulated = pair_of(MODULATED), noise = pair_of(NOISE), reverb = pair_of(TO_REVERB);
    s32 dry[2] = {}, wet[2] = {};
    noise_step();
    for (int n = 0; n < 24; n++) {
        Voice &v = g_voice[n];
        const u16 *reg = g_reg + n * 8;
        s32 out = 0;
        if (v.phase != OFF)
            out = (noise >> n & 1 ? (s16)g_noise : interpolated(v)) * v.level >> 15;
        u32 pitch = reg[PITCH];
        if (n && modulated >> n & 1)
            pitch = (u32)((s64)(s16)pitch * (g_voice[n - 1].out + 0x8000) >> 15) & 0xFFFF;
        // A voice that is silent reads on, as on the chip: the interrupt may come from it
        if ((pitch = std::min<u32>(pitch, 0x4000))) {
            u32 before = v.at;
            v.at += pitch;
            if (before < 14 * 4096 && v.at >= 14 * 4096)
                touch(v.block + 8);
            for (u32 i = before / 4096; i < v.at / 4096; i++) {
                if (i == 28)
                    break;
                memmove(v.history, v.history + 1, 6);
                v.history[3] = v.decoded[i];
            }
            if (v.at >= 28 * 4096) {
                v.at -= 28 * 4096;
                end_block(n);
                for (u32 i = 0; i < v.at / 4096; i++) {
                    memmove(v.history, v.history + 1, 6);
                    v.history[3] = v.decoded[i];
                }
            }
        }
        envelope(v, reg);
        v.out = out;
        for (int side = 0; side < 2; side++) {
            s32 heard = out * volume(g_volume[n][side], reg[side]) >> 15;
            dry[side] += heard;
            if (reverb >> n & 1)
                wet[side] += heard;
        }
    }
    const u32 control = g_reg[CONTROL / 2];
    for (int side = 0; side < 2; side++)
        g_reverb_in[side] += cut(wet[side]);
    if ((g_reverb_turn = !g_reverb_turn)) {
        const s32 in[2] = {g_reverb_in[0] / 2, g_reverb_in[1] / 2};
        g_reverb_in[0] = g_reverb_in[1] = 0;
        memcpy(g_reverb_before, g_reverb_out, sizeof g_reverb_out);
        if (control & REVERB_ON)
            reverb_step(in, g_reverb_out);
        else
            g_reverb_out[0] = g_reverb_out[1] = 0;
    }
    s32 movie[2] = {};
    movie_sample(movie);
    for (int side = 0; side < 2; side++) {
        // the movie comes in where the PS1 mixes the CD, with the full strength of it
        s32 echo = g_reverb_turn ? (g_reverb_before[side] + g_reverb_out[side]) / 2 : g_reverb_out[side];
        s32 all = cut(dry[side] + (echo * (s16)g_reg[REVERB_OUT / 2 + side] >> 15));
        all = all * volume(g_master[side], g_reg[MASTER / 2 + side]) >> 15;
        if ((control & (CHIP_ON | NOT_MUTE)) != (CHIP_ON | NOT_MUTE))
            all = 0;
        g_mix[g_mixed * 2 + side] = cut(all + movie[side]);
    }
    if (++g_mixed == 512)
        spu_give();
}

void run()
{
    u64 now = ev_now();
    for (; g_time + SAMPLE <= now; g_time += SAMPLE)
        sample();
}

void key_on(u32 voices)
{
    for (int n = 0; n < 24; n++)
        if (voices >> n & 1) {
            Voice &v = g_voice[n];
            v.block = v.repeat = g_reg[n * 8 + START] * 8u & 0x7FFF0;
            v.at = v.tick = 0;
            v.phase = ATTACK;
            v.level = 1;                        // the game takes a voice at 0 for one that has ended, and may look in the same moment
            v.last = v.before_last = 0;
            memset(v.history, 0, sizeof v.history);
            g_ended &= ~(1u << n);
            enter_block(v);
        }
}
void key_off(u32 voices)
{
    for (int n = 0; n < 24; n++)
        if (voices >> n & 1 && g_voice[n].phase != OFF)
            g_voice[n].phase = RELEASE, g_voice[n].tick = 0;
}
void look()
{
    if (g_reg[CONTROL / 2] & IRQ_ON && !g_irq && !g_looking) {
        g_looking = true;
        ev_schedule(EV_SOUND, LOOK);
    }
}
}

void spu_movie(const s16 *samples, size_t count)
{
    run();
    if (samples)
        g_movie.insert(g_movie.end(), samples, samples + count * 2);
    else
        g_movie.clear(), g_movie_at = 0;
}

void spu_give()
{
    if (g_mixed)
        host_sound(g_mix, g_mixed);
    g_mixed = 0;
}
void spu_beat()
{
    run();
    spu_give();
}

u32 spu_read(u32 reg)
{
    run();
    if (reg < 0x180) {
        const Voice &v = g_voice[reg / 16];
        if (reg / 2 % 8 == ENVELOPE)
            return (u32)v.level;
        if (reg / 2 % 8 == REPEAT)
            return v.repeat / 8;
    } else if (reg >= CURRENT_VOLUME && reg < CURRENT_VOLUME + 24 * 4) {
        return g_reg[(reg - CURRENT_VOLUME) / 4 * 8 + (reg / 2 & 1)] * 2 & 0xFFFF;
    }
    switch (reg) {
    case ENDED: return g_ended & 0xFFFF;
    case ENDED + 2: return g_ended >> 16;
    case STATUS: return (g_reg[CONTROL / 2] & 0x3F) | (g_irq ? 0x40 : 0);
    }
    return g_reg[reg / 2];
}

void spu_write(u32 reg, u32 value)
{
    run();
    g_reg[reg / 2] = (u16)value;
    if (reg < 0x180) {
        Voice &v = g_voice[reg / 16];
        if (reg / 2 % 8 == ENVELOPE)
            v.level = value & 0x7FFF;
        if (reg / 2 % 8 == REPEAT)
            v.repeat = value * 8 & 0x7FFF0;
        return;
    }
    switch (reg) {
    case KEY_ON: return key_on(value & 0xFFFF);
    case KEY_ON + 2: return key_on((value & 0xFF) << 16);
    case KEY_OFF: return key_off(value & 0xFFFF);
    case KEY_OFF + 2: return key_off((value & 0xFF) << 16);
    case TRANSFER_ADDRESS: g_transfer = value * 8 & 0x7FFFF; return;
    case FIFO:
        if (!(g_transfer & 7))
            touch(g_transfer);
        g_sound_ram[g_transfer] = (u8)value;
        g_sound_ram[g_transfer + 1] = (u8)(value >> 8);
        g_transfer = (g_transfer + 2) & 0x7FFFF;
        return;
    case CONTROL:
        if (!(value & IRQ_ON))
            g_irq = false;
        return look();
    }
}

void spu_dma(u32 ram, u32 words, bool to_chip)
{
    run();
    for (u32 i = 0; i < words * 4; i++) {
        if (!(g_transfer & 7))
            touch(g_transfer);
        if (to_chip)
            g_sound_ram[g_transfer] = LB(ram + i);
        else
            SB(ram + i, g_sound_ram[g_transfer]);
        g_transfer = (g_transfer + 1) & 0x7FFFF;
    }
}

void sys_sound(Ctx &c)
{
    g_looking = false;
    run();
    if (g_irq && !g_irq_told) {
        g_irq_told = true;
        sound_interrupt(c);
    }
    look();
}
