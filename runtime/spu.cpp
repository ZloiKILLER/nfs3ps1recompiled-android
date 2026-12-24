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
bool g_sound_by_voice = true;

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
    s16 wave[4 + 28];                           // the last four of the block before, then the block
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
bool g_reverb_ready;                            // g_echo goes with the registers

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
    memcpy(v.wave, v.wave + 28, 4 * sizeof v.wave[0]);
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
        v.wave[4 + i] = (s16)x;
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

// How a level moves. rate: shift << 2 | step
struct Slope { int rate; bool down, exponential; };
u32 wait_of(s32 level, Slope s)
{
    const u32 wait = 1u << std::max(0, (s.rate >> 2) - 11);
    return s.exponential && !s.down && level > 0x6000 ? wait * 4 : wait;
}
s32 step_of(s32 level, u32 &tick, Slope s)
{
    if (++tick < wait_of(level, s))
        return level;
    tick = 0;
    int step = (s.down ? -8 + (s.rate & 3) : 7 - (s.rate & 3)) * (1 << std::max(0, 11 - (s.rate >> 2)));
    if (s.exponential && s.down)
        step = step * level >> 15;
    return std::clamp(level + step, 0, 0x7FFF);
}

// bit 15: a slide; 14 exponential, 13 down, 12 of the negative side
s32 volume(Volume &v, u16 reg)
{
    if (!(reg & 0x8000))
        return v.level = (s16)(reg << 1);
    s32 size = step_of(std::min(std::abs(v.level), 0x7FFF), v.tick, {reg & 0x7F, (reg >> 13 & 1) != 0, (reg >> 14 & 1) != 0});
    return v.level = reg & 0x1000 ? -size : size;
}

Slope slope_of(Phase phase, const u16 *reg)
{
    const int a = reg[ADSR1], b = reg[ADSR2];
    switch (phase) {
    case ATTACK: return {a >> 8 & 0x7F, false, a >> 15 != 0};
    case DECAY: return {(a >> 4 & 15) * 4, true, true};
    case SUSTAIN: return {b >> 6 & 0x7F, (b >> 14 & 1) != 0, b >> 15 != 0};
    default: return {(b & 31) * 4, true, (b >> 5 & 1) != 0};
    }
}
void envelope(Voice &v, const u16 *reg)
{
    if (v.phase == OFF)
        return;
    v.level = step_of(v.level, v.tick, slope_of(v.phase, reg));
    if (v.phase == ATTACK && v.level == 0x7FFF)
        v.phase = DECAY;
    else if (v.phase == DECAY && v.level <= ((reg[ADSR1] & 15) + 1) << 11)
        v.phase = SUSTAIN;
    else if (v.phase == RELEASE && !v.level)
        v.phase = OFF;
}
// The same for `count` samples; levels: what it was at each before its step
void envelope(Voice &v, const u16 *reg, s32 *levels, u32 count)
{
    for (u32 i = 0; i < count;) {
        levels[i++] = v.level;
        const Phase was = v.phase;
        envelope(v, reg);
        // Mostly it waits then, or a step has changed nothing, at the loudest or at 0, and no other will. While the level stays there is no
        // other phase either: that has just been looked at.
        u32 still = count - i;
        if (v.phase != OFF) {
            const u32 wait = wait_of(v.level, slope_of(v.phase, reg));
            if (v.phase != was)
                still = 0;
            else if (!v.tick && v.level == levels[i - 1])
                v.tick = still % wait;
            else
                v.tick += still = v.tick + 1 < wait ? std::min(still, wait - 1 - v.tick) : 0;
        }
        for (; still; still--)
            levels[i++] = v.level;
    }
}

// The reverb, a step for two samples: comb filters and two all-pass filters over the end of the sound memory, all offsets in units of 8 bytes
enum { D_APF1, D_APF2, V_IIR, V_COMB1, V_COMB2, V_COMB3, V_COMB4, V_WALL, V_APF1, V_APF2, L_SAME, R_SAME, L_COMB1, R_COMB1, L_COMB2, R_COMB2,
       FROM_L_SAME, FROM_R_SAME, L_DIFF, R_DIFF, L_COMB3, R_COMB3, L_COMB4, R_COMB4, FROM_L_DIFF, FROM_R_DIFF, L_APF1, R_APF1, L_APF2, R_APF2,
       V_LEFT_IN, V_RIGHT_IN };
// Where each place it looks at lies from g_reverb_at: 0 to the area's size
struct Echo {
    u32 size;
    u32 wall_to[4], wall_old[4], wall_from[4], comb[4][2], pass[2][2], pass_back[2][2];
    s32 by[32];
} g_echo;

void reverb_ready()
{
    const u16 *reg = g_reg + REVERB / 2;
    const u32 size = (u32)sizeof g_sound_ram - g_reg[REVERB_AREA / 2] * 8u;             // at the least 8 bytes
    auto place = [&](s32 offset) { const s32 at = offset % (s32)size; return (u32)(at < 0 ? at + (s32)size : at); };
    static const int TO[4] = {L_SAME, R_SAME, L_DIFF, R_DIFF}, FROM[4] = {FROM_L_SAME, FROM_R_SAME, FROM_R_DIFF, FROM_L_DIFF};
    static const int COMB[4] = {L_COMB1, L_COMB2, L_COMB3, L_COMB4};
    g_echo.size = size;
    for (int i = 0; i < 4; i++) {
        g_echo.wall_to[i] = place(reg[TO[i]] * 8), g_echo.wall_old[i] = place(reg[TO[i]] * 8 - 2), g_echo.wall_from[i] = place(reg[FROM[i]] * 8);
        for (int side = 0; side < 2; side++)    // the registers of the right are next to those of the left
            g_echo.comb[i][side] = place(reg[COMB[i] + side] * 8);
    }
    for (int i = 0; i < 2; i++)
        for (int side = 0; side < 2; side++) {
            const s32 at = reg[L_APF1 + i * 2 + side] * 8;
            g_echo.pass[i][side] = place(at), g_echo.pass_back[i][side] = place(at - reg[D_APF1 + i] * 8);
        }
    for (int i = 0; i < 32; i++)
        g_echo.by[i] = (s16)reg[i];
    g_reverb_ready = true;
}
void reverb_step(const Echo &e, const s32 in[2], s32 out[2])
{
    if (g_reverb_at >= e.size)
        g_reverb_at = 0;
    const u32 now = g_reverb_at;
    u8 *const area = g_sound_ram + sizeof g_sound_ram - e.size;
    auto place = [&](u32 offset) { const u32 at = now + offset; return area + (at >= e.size ? at - e.size : at); };
    auto get = [&](u32 offset) { s16 v; memcpy(&v, place(offset), 2); return (s32)v; };
    auto put = [&](u32 offset, s32 value) { s16 v = cut(value); memcpy(place(offset), &v, 2); };
    auto times = [&](s32 v, int r) { return v * e.by[r] >> 15; };
    const s32 come[2] = {times(in[0], V_LEFT_IN), times(in[1], V_RIGHT_IN)};
    for (int i = 0; i < 4; i++) {               // left and right to the same side, then to the other
        const s32 old = get(e.wall_old[i]);
        put(e.wall_to[i], times(cut(come[i & 1] + times(get(e.wall_from[i]), V_WALL) - old), V_IIR) + old);
    }
    for (int side = 0; side < 2; side++) {
        s32 v = times(get(e.comb[0][side]), V_COMB1) + times(get(e.comb[1][side]), V_COMB2) + times(get(e.comb[2][side]), V_COMB3) +
                times(get(e.comb[3][side]), V_COMB4);
        for (int pass = 0; pass < 2; pass++) {
            const s32 back = get(e.pass_back[pass][side]);
            v = cut(v - times(back, V_APF1 + pass));
            put(e.pass[pass][side], v);
            v = times(v, V_APF1 + pass) + back;
        }
        out[side] = cut(v);
    }
    g_reverb_at = (now + 2) % e.size;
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

// By how much the four samples at a place count, for each of its 256 parts
struct Weights {
    s16 by[256][4];
    Weights()
    {
        for (int i = 0; i < 256; i++)
            by[i][0] = GAUSS[0xFF - i], by[i][1] = GAUSS[0x1FF - i], by[i][2] = GAUSS[0x100 + i], by[i][3] = GAUSS[i];
    }
} const g_weights;
// at: in the block, as Voice::at
s32 interpolated(const Voice &v, u32 at)
{
    const s16 *w = v.wave + (at >> 12), *by = g_weights.by[at >> 4 & 0xFF];
    return cut((by[0] * w[0] >> 15) + (by[1] * w[1] >> 15) + (by[2] * w[2] >> 15) + (by[3] * w[3] >> 15));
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

// What the voices give together, for as many samples as are made at once
constexpr u32 AT_ONCE = 64;
struct Mix { s32 noise[AT_ONCE], dry[2][AT_ONCE], wet[2][AT_ONCE]; };

void voice(int n, u32 count, Mix &mix)
{
    Voice &v = g_voice[n];
    const u16 *reg = g_reg + n * 8;
    const bool noise = pair_of(NOISE) >> n & 1, reverb = pair_of(TO_REVERB) >> n & 1;
    u32 pitch = reg[PITCH];
    if (n && pair_of(MODULATED) >> n & 1)       // then count is 1
        pitch = (u32)((s64)(s16)pitch * (g_voice[n - 1].out + 0x8000) >> 15) & 0xFFFF;
    pitch = std::min<u32>(pitch, 0x4000);
    if (v.phase == OFF) {
        // Nothing is heard of it, but it reads on, as on the chip: the interrupt may come from it, and the mark that it has ended
        u32 at = v.at + count * pitch;
        if (v.at < 14 * 4096 && at >= 14 * 4096)
            touch(v.block + 8);
        while (at >= 28 * 4096) {
            at -= 28 * 4096;
            end_block(n);
            if (at >= 14 * 4096)
                touch(v.block + 8);
        }
        v.at = at;
        v.out = 0;
        for (int side = 0; side < 2; side++)
            for (u32 i = 0; i < (reg[side] & 0x8000 ? count : 1); i++)
                volume(g_volume[n][side], reg[side]);
        return;
    }
    s32 out[AT_ONCE], levels[AT_ONCE];
    for (u32 i = 0; i < count;) {
        // to the sample that brings it to the end of the block
        const u32 from = v.at, part = pitch ? std::min(count - i, (28 * 4096 - from + pitch - 1) / pitch) : count - i;
        const bool ends = from + part * pitch >= 28 * 4096;
        if (v.phase != OFF) {
            envelope(v, reg, levels, part - ends);
            if (ends)
                levels[part - 1] = v.level;
            if (noise)
                for (u32 k = 0; k < part; k++)
                    out[i + k] = mix.noise[i + k] * levels[k] >> 15;
            else
                for (u32 k = 0; k < part; k++)
                    out[i + k] = interpolated(v, from + k * pitch) * levels[k] >> 15;
        } else {
            memset(out + i, 0, part * sizeof out[0]);
        }
        v.at += part * pitch;
        if (from < 14 * 4096 && v.at >= 14 * 4096)
            touch(v.block + 8);
        if (ends) {
            v.at -= 28 * 4096;
            end_block(n);
            envelope(v, reg);
        }
        i += part;
    }
    v.out = out[count - 1];
    for (int side = 0; side < 2; side++) {
        s32 *dry = mix.dry[side], *wet = mix.wet[side];
        if (reg[side] & 0x8000) {               // it slides
            for (u32 i = 0; i < count; i++) {
                const s32 h = out[i] * volume(g_volume[n][side], reg[side]) >> 15;
                dry[i] += h, wet[i] += reverb ? h : 0;
            }
            continue;
        }
        const s32 by = volume(g_volume[n][side], reg[side]);
        if (!by)
            continue;
        for (u32 i = 0; i < count; i++)
            dry[i] += out[i] * by >> 15;
        if (reverb)
            for (u32 i = 0; i < count; i++)
                wet[i] += out[i] * by >> 15;
    }
}

void samples(u32 count)
{
    Mix mix;
    for (int side = 0; side < 2; side++)
        memset(mix.dry[side], 0, count * sizeof(s32)), memset(mix.wet[side], 0, count * sizeof(s32));
    for (u32 i = 0; i < count; i++)
        noise_step(), mix.noise[i] = (s16)g_noise;
    for (int n = 0; n < 24; n++)
        voice(n, count, mix);

    if (!g_reverb_ready)
        reverb_ready();
    const u32 control = g_reg[CONTROL / 2];
    const bool on = (control & (CHIP_ON | NOT_MUTE)) == (CHIP_ON | NOT_MUTE);
    const s32 back[2] = {(s16)g_reg[REVERB_OUT / 2], (s16)g_reg[REVERB_OUT / 2 + 1]};
    for (u32 i = 0; i < count; i++) {
        for (int side = 0; side < 2; side++)
            g_reverb_in[side] += cut(mix.wet[side][i]);
        if ((g_reverb_turn = !g_reverb_turn)) {
            const s32 in[2] = {g_reverb_in[0] / 2, g_reverb_in[1] / 2};
            g_reverb_in[0] = g_reverb_in[1] = 0;
            memcpy(g_reverb_before, g_reverb_out, sizeof g_reverb_out);
            if (control & REVERB_ON)
                reverb_step(g_echo, in, g_reverb_out);
            else
                g_reverb_out[0] = g_reverb_out[1] = 0;
        }
        s32 movie[2] = {};
        movie_sample(movie);
        for (int side = 0; side < 2; side++) {
            // the movie comes in where the PS1 mixes the CD, with the full strength of it
            const s32 echo = g_reverb_turn ? (g_reverb_before[side] + g_reverb_out[side]) / 2 : g_reverb_out[side];
            const s32 all = cut(mix.dry[side][i] + (echo * back[side] >> 15)) * volume(g_master[side], g_reg[MASTER / 2 + side]) >> 15;
            g_mix[g_mixed * 2 + side] = cut((on ? all : 0) + movie[side]);
        }
        if (++g_mixed == 512)
            spu_give();
    }
}

// Each voice is played through all of the samples before the next one is looked at. That is not the chip's order, which goes sample by sample,
// and is only the same if none hangs on what another does meanwhile: a voice may give the pitch of the next, and the reverb writes into the
// memory that a voice may read.
bool apart()
{
    if (pair_of(MODULATED) & 0xFFFFFE)
        return false;
    if (g_reg[CONTROL / 2] & REVERB_ON)
        for (int n = 0; n < 24; n++)
            if (g_reg[n * 8 + PITCH] && std::max(g_voice[n].block, g_voice[n].repeat) + 16 * (AT_ONCE * 4 / 28 + 2) > g_reg[REVERB_AREA / 2] * 8u)
                return false;
    return true;
}

void run()
{
    const u64 now = ev_now();
    if (g_time + SAMPLE > now)
        return;
    u64 left = (now - g_time) / SAMPLE;
    while (left) {
        const u32 count = (u32)std::min<u64>(left, AT_ONCE);
        for (u32 i = 0, step = g_sound_by_voice && apart() ? count : 1; i < count; i += step, g_time += step * SAMPLE)
            samples(step);
        left -= count;
    }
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
            memset(v.wave, 0, sizeof v.wave);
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
    if (reg >= REVERB || reg == REVERB_AREA)
        g_reverb_ready = false;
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
