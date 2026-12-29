// The GPU backends that draw with OpenGL ES, 3.0 (gpu_gles.cpp) or 2.0 (gpu_gles2.cpp); one of them for the whole run. All of it on the thread the context is current on.
#pragma once
#include <chrono>
#include <ctime>

#include "gpu.h"

// Work for the graphics chip so far, for the measurements of tests/gpu_compare.cpp
struct GpuWork {
    unsigned batches = 0, turns = 0;    // draws, and changes from the picture side to the texture side
};
inline GpuWork gpu_gles_work;

// For the log: what the time for a picture goes to, in ms, and what is sent to the chip for it. Whoever reads it clears it.
struct GpuTimes {
    double order = 0, send = 0, draw = 0;       // of all that waited: putting the numbers in order, handing the buffers over, the draws
    double last = 0;                            // the picture into the window
    double waited = 0;                          // how much of that the thread was not at work, of the last picture alone: Mali waits there for
                                                // room in the screen's queue, and not when the picture is handed over
    unsigned places = 0, corners = 0, numbers = 0;      // bytes
    unsigned again = 0, made = 0;               // corners that the chip still had, and others
    unsigned runs = 0;                          // draws that were parted for that
    unsigned alone = 0, went_on = 0;            // polygons given one by one, and those of them that went the way of an earlier one
    unsigned looked = 0, found = 0;             // how often a texture was asked for, and how often it had been found out before
    unsigned emptied = 0;                       // how often the smooth textures that are made ready had to be made anew, for want of room
    int filled = 0;                             // how much of that room they take, of 1000
};
inline GpuTimes gpu_gles_times;
// Called before the chip gets any draws of a picture: whoever has put off handing over the one before has to do it then. Later some drivers would
// take that one for done only with these draws. nullptr: nobody puts it off
inline void (*gpu_gles_before_draws)() = nullptr;
inline double gpu_gles_thread_ms()              // how long this thread has been on a core
{
#ifdef CLOCK_THREAD_CPUTIME_ID
    timespec t = {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1000 + (double)t.tv_nsec / 1e6;
#else
    return 0;
#endif
}
class Lap {
public:
    double lap()            // ms since the last one
    {
        const auto was = last_;
        last_ = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(last_ - was).count();
    }

private:
    std::chrono::steady_clock::time_point last_ = std::chrono::steady_clock::now();
};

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
