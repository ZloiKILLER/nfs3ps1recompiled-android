// What the game needs of the program around it: the Android application, or the run without a window on the PC.
#pragma once
#include <atomic>
#include <cstdint>

struct Disc;

// What the player has chosen beyond the PS1 (native_world.cpp).
struct Look {
    bool detail = false;        // cars and the track always in their finest form
    int reach = 1;              // the track so many times as far (2 or 4), and all that is to the sides
    bool both = false;          // that for two players as well
    bool wide = false;          // more to the sides than on the PS1: gpu_wide()
};
extern Look g_look;

// The ground near the camera by the port's own function (native_road.cpp) or by the game's. Both draw the same; the checks have them side by side.
struct Ctx;
inline bool g_near_road = true;
void near_road_draw(Ctx &c);
int near_road_check(bool on);       // from now on both at each call, and a stop where they differ. Gives how many calls were compared before.

inline bool g_movies = true;      // false: they are left out
inline std::atomic<unsigned> g_picture_halves{2};    // of a beat for each picture of a race: 1 is 120 a second, 2 is 60, 4 is 30
unsigned port_halves();           // the number of the half of a beat that a picture is for
// Where the last picture of a race had the first player's camera and the first two cars, 3 and 9 words in the game's units: for the checks (native_fine.cpp).
struct Drawn {
    int32_t camera[12], car[2][12];
    bool evenly;                  // between two steps
};
extern Drawn g_drawn;
bool port_racing();               // a race is driven just now, and not stopped for its menu

// ---- given by the host ---------------------------------------------------------
// The buttons of a pad as the PS1 has them, a set bit is pressed: Select 1, L3 2, R3 4, Start 8, Up 10h, Right 20h, Down 40h, Left 80h,
// L2 100h, R2 200h, L1 400h, R1 800h, Triangle 1000h, Circle 2000h, Cross 4000h, Square 8000h.
struct HostPad {
    bool connected;
    uint16_t buttons;
    uint8_t right_x, right_y, left_x, left_y;   // 80h in the middle
};
void host_pad(int port, HostPad &pad);          // port 0 or 1; called about 60 times a second on the game's thread
void host_frame();                              // after each picture: handle the system's events; may block while the app is in the background
void host_sound(const int16_t *samples, int count);     // 44100 a second of the game's time: count pairs, left and right; must not wait
void host_log(const char *line);
[[noreturn]] void host_stop(const char *why);   // the game cannot go on

// ---- given by the port ---------------------------------------------------------
// Runs the game on the calling thread; the GPU backend is there already (gpu_init). It does not come back.
[[noreturn]] void port_run(Disc *disc);
// The time of the game stands still between the two. From any thread.
void port_pause();
void port_resume();
// For runs that have to repeat: the game's clock goes by the picture and by the poll, not by the time of day. Before port_run().
void port_fixed_clock();
void port_real_clock();                         // on the game's thread, while it runs with the fixed one: goes on with the real one
void port_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
