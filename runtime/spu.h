// The sound chip: registers, sound memory, 24 voices, the reverb, the interrupt at an address. It goes by the game's time, and what it
// plays goes to host_sound().
#pragma once
#include "psx.h"

u32 spu_read(u32 reg);                          // reg: from 1F801C00h, even
void spu_write(u32 reg, u32 value);
void spu_dma(u32 ram, u32 words, bool to_chip); // DMA channel 4, at once

void spu_beat();                                // many times a second: plays on to the present moment and hands it to the host
void spu_give();                                // hands to the host what is played already

// The sound of a movie, count pairs of samples at 37800 Hz, played after what is still left of it. nullptr: it is over.
void spu_movie(const s16 *samples, size_t count);

extern u8 g_sound_ram[0x80000];
extern bool g_sound_by_voice;                  // false: sample by sample as the chip does, for the checks; slower, the same sound
