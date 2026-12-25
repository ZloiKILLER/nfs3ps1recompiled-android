// The GPU backends that draw with OpenGL ES, 3.0 (gpu_gles.cpp) or 2.0 (gpu_gles2.cpp); one of them for the whole run. All of it on the thread the context is current on.
#pragma once
#include "gpu.h"

// Work for the graphics chip so far, for the measurements of tests/gpu_compare.cpp
struct GpuWork {
    unsigned batches = 0, turns = 0;    // draws, and changes from the picture side to the texture side
};
inline GpuWork gpu_gles_work;

// What a picture may have that the PS1's has not.
struct GpuBetter {
    bool full_colour = false;       // 8 bits a channel in place of 5, and no dithering
    bool soft_textures = false;     // of triangles with exact points: a pixel has a mixture of the four texels around it. And movies and photos (Enlarged)
    bool soft_edges = false;        // of all triangles: a pixel on an edge has a part of either side
    bool haze = false;              // draws GpuVertex::haze
    bool sharp = false;             // GpuStyle::sharp: smooth outlines
    bool soft_holes = false;        // GpuStyle::holes: a pixel on the edge of what a texture shows has a part of either side
    bool television = false;        // the window shows the picture as an old television: Television in gles_common.h
};

inline GpuBetter gpu_gles_is;       // what of it is on, for the same check

// better: what the chip cannot do is left out, and the log says so.
// scale: pixels of the picture for one of the PS1's, 1 to 6; less if there is no memory for it. nullptr if the context cannot do it (the reason is logged).
// gles2: with nothing but what OpenGL ES 2.0 has, whatever the context.
GpuBackend *gpu_gles_create(int scale, bool gles2, const GpuBetter &better = {});
void gpu_gles_window(int width, int height);    // the window's size in pixels; the picture is 4:3 in its middle
void gpu_gles_stretch(bool whole_window);
void gpu_gles_fps(int fps);                     // the number over the picture from the next one on, see fps.h; -1: none
// The application is about to leave the screen: keeps VRAM in the program's memory, as the context may be gone after.
void gpu_gles_suspend();
// It is back, and a context is current. new_context: everything made in the old one is lost, make it again and put VRAM back.
// false: the new context cannot draw, and the game cannot go on.
bool gpu_gles_resume(bool new_context);
void gpu_gles_again();                          // the last picture once more, for a window that has lost it
// For tests/gpu_compare.cpp: as if there were memory for scales up to this one only, and perhaps none for the copy of the picture.
void gpu_gles_pretend(int highest_scale, bool snapshot, bool few_bits = false);   // the last: GLES 2 fragment shaders with 16 bits, as on Mali-400
// For the same: false keeps bit 15 of all that is drawn as the PS1 has it, at the cost of more draws. Before gpu_gles_create().
void gpu_gles_merge(bool on);
// Whether what of a race's picture will be covered is left out (on at first): the same picture with less work. Before gpu_gles_create().
void gpu_gles_skip_hidden(bool on);
// Before gpu_gles_open(): in a race what has exact points is nearer or farther by its depth at each pixel, and not as the game's list has it.
void gpu_gles_true_depth(bool on);
