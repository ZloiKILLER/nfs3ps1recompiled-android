// Where things are, finer than the game tells the GTE: it cuts matrices to 1/4096 and places to 1/64 m, which on the PS1's picture is less than
// a pixel and at six times its size makes all that is near tremble. The game still gets the same whole numbers; the exact points
// (psx.h, "screen points") are worked out from what they were cut from. Only while gte_fine is on. The horizon and the clouds are here, too, at all times.
#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "addresses.h"
#include "events.h"
#include "gpu.h"
#include "gpu_queue.h"
#include "gte.h"
#include "port.h"
#include "psx.h"

namespace {
constexpr float ONE = 65536.0f;                 // the game's own numbers have 16 bits behind the point

float number(u32 a) { return (float)(s32)LW(a); }

// A matrix of the game goes to the GTE lying on its side
void upright(u32 matrix, float *m)
{
    for (u32 row = 0; row < 3; row++)
        for (u32 i = 0; i < 3; i++)
            m[3 * row + i] = number(matrix + 12 * i + 4 * row) / ONE;
}
void turn(Ctx &c, u32 matrix)
{
    if (!gte_fine)
        return;
    float m[9];
    upright(matrix, m);
    gte_fine_turn(c.gte.c, m);
}
void move(Ctx &c, u32 place)
{
    if (!gte_fine)
        return;
    const float t[3] = {number(place) / 1024, number(place + 4) / 1024, number(place + 8) / 1024};
    gte_fine_move(c.gte.c + 5, t);
}

// (part, workspace): the part's matrix is at +0Ch, its place before the camera at +30h. The functions for cars load them in their own ways:
// with the screen's y downwards or upwards, in 1/64 or 1/256 m.
void car(u32 part)
{
    if (!gte_fine)
        return;
    float m[9];
    upright(part + 0x0C, m);
    s32 cut[9];
    for (u32 row = 0; row < 3; row++)
        for (u32 i = 0; i < 3; i++)
            cut[3 * row + i] = (s32)LW(part + 0x0C + 12 * i + 4 * row) >> 4;
    for (int down = 0; down < 2; down++) {
        const auto two = [&](int a, int b) { return (u32)(cut[a] & 0xFFFF) | (u32)cut[b] << 16; };
        const u32 words[5] = {two(0, 1), two(2, 3), two(4, 5), two(6, 7), (u32)(s32)(s16)cut[8]};
        gte_fine_turn(words, m);
        for (u32 shift : {8u, 10u}) {
            const float unit = (float)(1u << shift);
            u32 place[3];
            float t[3];
            for (u32 i = 0; i < 3; i++) {
                const float sign = i == 1 && down ? -1.0f : 1.0f;
                place[i] = LW(part + 0x30 + 4 * i);
                t[i] = sign * (float)(s32)place[i] / unit;
                place[i] = (u32)((s32)place[i] >> shift);
                if (i == 1 && down)
                    place[i] = 0u - place[i];
            }
            gte_fine_move(place, t, shift == 8 ? 4.0f : 1.0f);
        }
        for (int i = 3; i < 6; i++)
            cut[i] = -cut[i], m[i] = -m[i];
    }
}
}

// ---- the loaders ---------------------------------------------------------------
void T_LoadTurn(Ctx &c);
void T_LoadMove(Ctx &c);
void T_LoadTurnMove(Ctx &c);
void T_LoadMoveOnly(Ctx &c);
void T_LoadTurnOnly(Ctx &c);
void T_LoadTurnToo(Ctx &c);
void N_LoadTurn(Ctx &c)                         // (matrix, where it goes)
{
    const u32 matrix = c.r[4];
    T_LoadTurn(c);
    turn(c, matrix);
}
void N_LoadMove(Ctx &c)                         // (place, where it goes)
{
    const u32 place = c.r[4];
    T_LoadMove(c);
    move(c, place);
}
void N_LoadTurnMove(Ctx &c)                     // (matrix, place or 0)
{
    const u32 matrix = c.r[4];
    T_LoadTurnMove(c);                              // the place goes by the next one
    turn(c, matrix);
}
void N_LoadMoveOnly(Ctx &c)
{
    const u32 place = c.r[4];
    T_LoadMoveOnly(c);
    move(c, place);
}
void N_LoadTurnOnly(Ctx &c)
{
    const u32 matrix = c.r[4];
    T_LoadTurnOnly(c);
    turn(c, matrix);
}
void N_LoadTurnToo(Ctx &c)
{
    const u32 matrix = c.r[4];
    T_LoadTurnToo(c);
    turn(c, matrix);
}

// (place, to): turns a place by the matrix in the GTE, by which it comes out in whole 1/64 m. The game hands the place over in 16 bits, enough for
// 512 m; the longer view has things and parts of the track farther than that, which came out 1024 m beside where they are. Those are turned whole.
void T_TurnedPlace(Ctx &c);
void N_TurnedPlace(Ctx &c)
{
    const u32 from = c.r[4], to = c.r[5];
    const s32 place[3] = {(s32)LW(from), (s32)LW(from + 4), (s32)LW(from + 8)};
    bool far = false;
    for (const s32 p : place)
        far = far || p >> 10 != (s16)(p >> 10);
    T_TurnedPlace(c);
    if (far) {
        const u32 *t = c.gte.c;
        const s16 rows[3][3] = {{(s16)t[0], (s16)(t[0] >> 16), (s16)t[1]}, {(s16)(t[1] >> 16), (s16)t[2], (s16)(t[2] >> 16)}, {(s16)t[3], (s16)(t[3] >> 16), (s16)t[4]}};
        for (u32 i = 0; i < 3; i++) {
            s64 sum = (s64)(s32)t[5 + i] << 12;
            for (u32 k = 0; k < 3; k++)
                sum += (s64)rows[i][k] * (place[k] >> 10);
            SW(to + 4 * i, (u32)(sum >> 12) << 10);
        }
    }
    float m[9];
    if (!gte_fine || !gte_fine_now(c.gte, m))
        return;
    const float most = far ? 0x20000 : 0x2000;      // so much may come of what was cut off
    for (u32 i = 0; i < 3; i++) {
        const float moved = (float)(s32)c.gte.c[5 + i] * 1024;
        const float is = m[3 * i] * (float)place[0] + m[3 * i + 1] * (float)place[1] + m[3 * i + 2] * (float)place[2] + moved, was = number(to + 4 * i);
        if (std::fabs(is - was) < most)
            SW(to + 4 * i, (u32)(s32)std::lround(is));
    }
}

// (view + 44h, view + 38h, how many, places in the world, [sp+10h] where they go): what lies on the ground, as the cars' shadows
void T_PlacesInView(Ctx &c);
void N_PlacesInView(Ctx &c)
{
    const u32 matrix = c.r[4], camera = c.r[5] - 0x30, count = c.r[6], places = c.r[7], to = LW(c.r[29] + 0x10);
    T_PlacesInView(c);
    if (!gte_fine || matrix != camera + 0x3C)
        return;
    float m[9];
    upright(matrix, m);
    for (u32 n = 0; n < count; n++) {
        float v[3], place[3];
        for (u32 i = 0; i < 3; i++)
            v[i] = (float)(s32)(LW(places + 12 * n + 4 * i) - LW(camera + 4 * i)) / 1024;
        for (u32 i = 0; i < 3; i++)
            place[i] = m[3 * i] * v[0] + m[3 * i + 1] * v[1] + m[3 * i + 2] * v[2];
        gte_fine_vertex((s16)LH(to + 8 * n), (s16)LH(to + 8 * n + 2), (s16)LH(to + 8 * n + 4), place);
    }
}

// ---- the cars ------------------------------------------------------------------
void T_CarPlain(Ctx &c);
void T_CarNear(Ctx &c);
void T_CarMirror(Ctx &c);
// (part, workspace). In a picture that is shown moved all faces are wanted, see gte_sides: +2Ch says which way round the game has them.
bool all_faces();
namespace {
// Not the few parts that the plain one of the two splits by RTPT (see gte_face): there the game's own choice stays.
constexpr u32 SPLIT_PARTS = at(0x80109E00);
struct Sides {
    Sides(u32 part, u32 workspace, bool plain)
    {
        if (all_faces() && !(plain && LW(SPLIT_PARTS + 4 * LW(part + 0x3C))))
            gte_sides = LW(workspace + 0x2C) ? -1 : 1;
    }
    ~Sides() { gte_sides = 0, gte_face = 0; }
};
}
void N_CarPlain(Ctx &c) { car(c.r[4]); Sides sides(c.r[4], c.r[5], true); T_CarPlain(c); }
void N_CarNear(Ctx &c) { car(c.r[4]); Sides sides(c.r[4], c.r[5], false); T_CarNear(c); }
void N_CarMirror(Ctx &c) { car(c.r[4]), T_CarMirror(c); }

// ---- the sky -------------------------------------------------------------------
// A panorama of the horizon on a ring of 16 flat pieces around the camera, and above it a dome of 16 by 4 pieces with the clouds. The PS1 puts
// a piece's texture evenly over the screen, though one end is farther than the other, so that it does not turn as fast as the world does; of
// the panorama it projects only the lower edge and shifts it by as many pixels as the upper one is higher in the middle; the dome lies lower
// than it should and is shifted up again on the screen. As exact points all of it is where a camera would see it, and what is right in front
// stays where it was.
namespace {
constexpr u32 GP = at(0x80125830), RING = GP + 0x9C4, LOWER = GP + 0x9D4, HEIGHT = GP + 0x9D8, FLAT_CLOUDS = GP + 0x9DC;
constexpr u32 DOME = at(0x8010B368), NO_MOVE = at(0x800485E8), DOME_MOVE = at(0x800485F4);
constexpr u32 LOWER_ROW = 0x7C, UPPER_ROW = 0x38, EDGE_ROW = 0xC0, DOME_POINTS = 0x38;

u32 sky_workspace;                              // 0: no sky is being drawn
float sky_turn[9];

void note_sky(float lens);
Exact seen(const Ctx &c, float x, float y, float z)
{
    const float *m = sky_turn;
    const float depth = m[6] * x + m[7] * y + m[8] * z;
    if (depth <= 0)
        return {0, 0, 0};
    const float q = (float)(c.gte.c[26] & 0xFFFF) / depth;
    note_sky((float)(c.gte.c[26] & 0xFFFF));
    return {(m[0] * x + m[1] * y + m[2] * z) * q * ((float)gte_width / 4096.0f) + (float)(s32)c.gte.c[24] / ONE,
            (m[3] * x + m[4] * y + m[5] * z) * q + (float)(s32)c.gte.c[25] / ONE, depth, 0, 0, gte_owner};
}
void put(u32 a, const Exact &exact)
{
    if (ScreenPoint *p = psx_point(a))
        *p = {LW(a), exact};
}
Exact between(const Exact &a, const Exact &b, float way)
{
    const float za = a.z * (1 - way), zb = b.z * way, z = za + zb;
    if (a.z <= 0 || b.z <= 0 || z <= 0)
        return {0, 0, 0};
    return {(a.x * za + b.x * zb) / z, (a.y * za + b.y * zb) / z, z, 0, 0, a.owner};
}
}

// (view, workspace)
void T_Horizon(Ctx &c);
void N_Horizon(Ctx &c)
{
    const u32 packets = c.r[5] + 4, first = LW(packets);
    sky_workspace = c.r[5];                 // even if the picture is not drawn with them: the haze looks at the sky by its points
    upright(c.r[4] + 0x44, sky_turn);
    for (int i = 3; i < 6; i++)
        sky_turn[i] = -sky_turn[i];
    T_Horizon(c);
    sky_workspace = 0;
    for (u32 a = first; a < LW(packets); a += 4) {          // for the haze: this is the sky and not the world
        ScreenPoint *p = psx_point(a);
        if (p && p->word == LW(a) && p->exact.z > 0 && p->exact.z < SKY_FAR)
            p->exact.z *= SKY_FAR;
    }
}

// (to, from, towards, how far, [sp+10h] how many, [sp+14h] whether each has its own way): points on the way between two rows
void T_HorizonRow(Ctx &c);
void N_HorizonRow(Ctx &c)
{
    const u32 to = c.r[4], from = c.r[5], towards = c.r[6], way = c.r[7], count = LW(c.r[29] + 0x10), own = LW(c.r[29] + 0x14);
    T_HorizonRow(c);
    if (!sky_workspace)
        return;
    if (to == sky_workspace + EDGE_ROW)         // the first call: both edges are there
        for (u32 i = 0; i < 17; i++) {
            const u32 p = LW(RING) + 8 * i;
            const float x = (s16)LH(p), z = (s16)LH(p + 4), low = number(LOWER), high = low + number(HEIGHT);
            put(sky_workspace + LOWER_ROW + 4 * i, seen(c, x, low, z));
            put(sky_workspace + UPPER_ROW + 4 * i, seen(c, x, high, z));
        }
    for (u32 i = 0; i < count; i++) {
        const ScreenPoint *a = psx_point(from + 4 * i), *b = psx_point(towards + 4 * i);
        if (a && b && a->word == LW(from + 4 * i) && b->word == LW(towards + 4 * i))
            put(to + 4 * i, between(a->exact, b->exact, number(own ? way + 4 * i : way) / ONE));
    }
}

// (workspace)
void T_Clouds(Ctx &c);
void N_Clouds(Ctx &c)
{
    const u32 workspace = c.r[4], first = LW(workspace + 4);
    T_Clouds(c);
    if (!sky_workspace)
        return;
    const bool lowered = !LW(FLAT_CLOUDS);
    const u32 move = lowered ? DOME_MOVE : NO_MOVE;
    Exact points[85];
    for (u32 i = 0; i < 85; i++) {
        const u32 p = DOME + 8 * i;
        const float x = (float)(s16)LH(p) + number(move) / 1024, z = (float)(s16)LH(p + 4) + number(move + 8) / 1024;
        float y = (float)(s16)LH(p + 2) + number(move + 4) / 1024;
        if (lowered)
            y -= number(move + 4) / 4096 / (float)(c.gte.c[26] & 0xFFFF) * std::hypot(x, z);
        points[i] = seen(c, x, y, z);
    }
    // what is out of sight has no packet: they are told by their words
    const u32 end = LW(workspace + 4);
    u32 packet = first;
    for (u32 n = 0; n < 64; n++) {
        const u32 corner = n + n / 16, corners[4] = {corner + 17, corner + 18, corner, corner + 1};
        for (u32 at = packet; at < packet + 0x40 && at + 0x24 <= end; at += 4) {
            bool same = true;
            for (u32 i = 0; i < 4; i++)
                same = same && LW(at + 8 + 8 * i) == LW(workspace + DOME_POINTS + 4 * corners[i]);
            if (!same)
                continue;
            for (u32 i = 0; i < 4; i++)
                put(at + 8 + 8 * i, points[corners[i]]);
            packet = at + 0x24;
            break;
        }
    }
}

// ---- between two steps ---------------------------------------------------------
// The race goes on in steps, 64 a second, but a phone shows 60 pictures a second: four times a second the world would go two steps at once.
// Besides, all turn only at every other step. So while a picture is drawn the cars and the cameras are put to where they were at a moment
// that goes on evenly, 0.7 of a step ago, taking the middle of it and of the one a step before. Then they get their own places back: the
// race itself knows nothing of it.
// A replay may go slower or faster: the game then takes a step at every fourth or second beat only, or two at each. So steps are counted here.
namespace {
constexpr u32 BEATS = at(0x801083E0), CARS = at(0x800F8218), CAR_COUNT = at(0x80125F98);
constexpr u32 CAMERA_PLACE = at(0x800F7A9C), CAMERA_TURN = at(0x800F7AB4), CAMERA_KIND = at(0x800F7A90), CAMERA_BYTES = 0x144;    // one for each player
constexpr u32 REPLAY = at(0x80125FBC), REPLAY_SPEED = at(0x800FD838), REPLAY_STOPPED = at(0x801083D8), SHOWN_CAMERA = at(0x800FD73C);
constexpr double BEATS_A_HALF = 32.0 * (double)VBLANK_CYCLES / (double)CPU_HZ;

constexpr u32 HISTORY = 8;                      // steps
struct Mover {
    u32 place = 0, turn = 0;                    // where the game has them, 3 and 9 words
    s32 past[HISTORY][12];
    u32 known = 0;

    u32 word(u32 i) const { return i < 3 ? place + 4 * i : turn + 4 * (i - 3); }
    void add(s64 step)
    {
        for (u32 i = 0; i < 12; i++)
            past[step % HISTORY][i] = (s32)LW(word(i));
        known = std::min(known + 1, HISTORY);
    }
    bool knows(s64 step, s64 latest) const { return step >= 0 && step <= latest && latest - step < (s64)known; }
    // Whether it has not moved from one step to the next but has been put elsewhere
    bool put_there(s64 before, s64 after) const
    {
        for (u32 i = 0; i < 12; i++)
            if (std::fabs((double)past[after % HISTORY][i] - (double)past[before % HISTORY][i]) > (i < 3 ? 8 * 65536.0 : 32768.0))
                return true;
        return false;
    }
    // Where it was at that step. False: nothing to go by.
    bool at(double step, s64 latest, double *to) const
    {
        const s64 before = (s64)std::floor(step), after = (s64)std::ceil(step);
        if (!knows(before, latest) || after > latest || put_there(before, after))
            return false;
        for (u32 i = 0; i < 12; i++) {
            const double a = past[before % HISTORY][i], b = past[after % HISTORY][i];
            to[i] = a + (b - a) * (step - (double)before);
        }
        return true;
    }
    // Whether it is still where the last step has left it
    bool stays(s64 latest) const
    {
        for (u32 i = 0; i < 12; i++)
            if (past[latest % HISTORY][i] != (s32)LW(word(i)))
                return false;
        return true;
    }
};
Mover movers[2 + 16];
u32 camera_kind[2][HISTORY];
s64 last_step = -1, last_beat = -1;             // the number of the last step, and the game's beat it was at
double moment;
double moment_drawn;                            // port_moment() of the last picture

u32 mover_count() { return 2 + std::min(LW(CAR_COUNT), 16u); }
u32 mover_place(u32 i) { return i < 2 ? CAMERA_PLACE + CAMERA_BYTES * i : LW(CARS + 4 * (i - 2)) + 0x98; }

// Steps a beat
double speed()
{
    constexpr double OF[4] = {0.25, 0.5, 1, 2};
    return LW(REPLAY) == 2 ? OF[LW(REPLAY_SPEED) & 3] : 1;
}
// Whether the beat is one more than that of the last step. A replay may have two steps at one beat, or none for up to three.
bool goes_on(s64 beat) { return LW(REPLAY) == 2 ? beat >= last_beat && beat <= last_beat + 4 : beat == last_beat + 1; }

// Whether the picture is of what the last step has left, and not of a race that has just begun anew
bool steps_done()
{
    const s64 beats = (s64)(s32)LW(BEATS) - last_beat;
    return LW(REPLAY) == 2 ? beats >= 1 && beats <= 4 : beats == 1;
}

// Whether both cameras have gone from the step before to this one, and none has been put elsewhere
bool one_shot(s64 step)
{
    for (u32 i = 0; i < 2; i++)
        if (!movers[i].knows(step - 1, last_step) || camera_kind[i][(step - 1) % HISTORY] != camera_kind[i][step % HISTORY] || movers[i].put_there(step - 1, step))
            return false;
    return true;
}

void note_drawn(bool evenly)
{
    g_drawn.evenly = evenly;
    for (u32 i = 0; i < 12; i++) {
        g_drawn.camera[i] = (s32)LW(SHOWN_CAMERA + 4 * i);
        for (u32 n = 0; n < std::min(LW(CAR_COUNT), 2u); n++) {
            const u32 car = LW(CARS + 4 * n) + 0x98;
            g_drawn.car[n][i] = (s32)LW(i < 3 ? car + 4 * i : car + 0x4C + 4 * (i - 3));
        }
    }
}
}
Drawn g_drawn;

void T_Step(Ctx &c);
void N_Step(Ctx &c)
{
    T_Step(c);
    const s64 beat = (s32)LW(BEATS);
    if (g_step_done)
        g_step_done((int)beat);
    const bool on = last_step >= 0 && goes_on(beat);
    last_beat = beat;
    last_step = beat < 0 ? -1 : on ? last_step + 1 : 0;
    if (last_step < 0)
        return;
    if (!on)
        moment = 0;
    for (u32 i = 0; i < 2; i++)
        camera_kind[i][last_step % HISTORY] = LW(CAMERA_KIND + CAMERA_BYTES * i);
    for (u32 i = 0; i < mover_count(); i++) {
        Mover &m = movers[i];
        const u32 place = mover_place(i);
        if (!on || m.place != place)
            m = Mover{}, m.place = place, m.turn = i < 2 ? CAMERA_TURN + CAMERA_BYTES * i : place - 0x98 + 0xE4;
        m.add(last_step);
    }
}

// ---- a picture that is shown several times ----------------------------------------
// See g_fast in port.h. The game draws it as it is, at every second beat; where the cameras and the cars are goes along with it.
void gpu_keep_picture(const Scene &s, int x, int y);
void T_Picture(Ctx &c);
bool gpu_new_picture();
enum class Drew { USUAL, KEPT, STOPPED, NOTHING };
namespace {
constexpr u32 PLAYERS = at(0x800F9F54), GHOST_ON = at(0x800F9F6C), GHOST = at(0x80125FB8), REAL_CARS = at(0x80125C84);
constexpr u32 SCREENS = at(0x80109940), SCREEN_NOW = at(0x80126118);       // the two pictures' display settings, and which is to be drawn next
Scene scene;
SceneView last_view[2], shown_last[2];           // of the last picture and of the one before
float wider = 1;                                // how much more to the sides it is drawn than is shown
bool scene_open, scene_told;                    // a picture is being drawn; all views have begun
Drew drew = Drew::USUAL;
bool kept;
s64 drawn_beat = -1, drawn_step = -1;
// The sky of a view has an H of its own
void note_sky(float lens)
{
    if (scene_open && gte_owner)
        scene.view[((gte_owner & 0xFF) - 1) & 1].sky = lens;
}
double number(u32 a, double unit) { return (double)(s32)LW(a) / unit; }

ScenePlace place_at(u32 place, u32 turn)
{
    ScenePlace p;
    for (u32 i = 0; i < 3; i++)
        p.place[i] = number(place + 4 * i, 65536);
    for (u32 i = 0; i < 9; i++)
        p.turn[i] = number(turn + 4 * i, 65536);
    return p;
}
void fast_picture(Ctx &c)
{
    const s64 beat = (s32)LW(BEATS), since = beat - drawn_beat;
    // All turn at every second step, those of the odd beats: a picture is of one of these, if the phone keeps up.
    // The first after a pause is always drawn: it is there that the game gives back the memory of the pause, even if the race is left.
    if (kept && since > 0 && since < 3 && !(since == 2 && (beat & 1)) && !scene.anew) {
        drew = Drew::NOTHING;
        return;
    }
    scene = Scene{};
    scene.step = last_step;
    scene.steps_a_second = 64 * speed() * (ev_fixed() ? 1 : ev_speed());     // the menus have fitted the beat to the screen, and it stays so in the race
    scene.turned = (beat & 1) || since > 2;
    scene.stands = LW(REPLAY) == 2 && LW(REPLAY_STOPPED);
    scene.anew = !kept || since < 0 || last_step < drawn_step;
    drawn_beat = beat, drawn_step = last_step;
    scene_open = true, scene_told = false;
    kept = true;
    wider = 1;
    for (int v = 0; v < 2; v++)
        wider = std::max(wider, redraw_wider(shown_last[v], last_view[v]));
    // so much may come in from the side, in pixels times the depth: the camera of a replay goes along beside a car
    gpu_keep(true, wider, SPARE_GROUND * std::max({190.0f, last_view[0].lens, last_view[1].lens}));
    T_Picture(c);
    gpu_keep(false);
    scene_open = false;
    const u32 at = SCREENS + 28 * (LW(SCREEN_NOW) & 1);
    if (g_fast)                                     // the thread may have been lost in the meantime
        gpu_keep_picture(scene, (int)LH(at), (int)LH(at + 2));
    scene.anew = false;
    std::copy(last_view, last_view + 2, shown_last);
    std::copy(scene.view, scene.view + 2, last_view);
    drew = since == 0 ? Drew::STOPPED : Drew::KEPT;
}
}
Drew race_drew() { return drew; }
bool race_moves() { return scene_open && gte_points && gte_owner; }
// The ground near the camera is kept beside the picture, too: only where there is room for it, see N_DrawMemory()
bool race_spares() { return race_moves() && (g_look.detail || g_look.reach > 1 || g_look.wide); }
// Only where there is room for twice as much: see N_DrawMemory()
bool all_faces() { return scene_open && gte_points && gte_owner >> 8 && (g_look.detail || g_look.reach > 1 || g_look.wide); }
bool race_kept() { return kept && (scene_open || !gpu_new_picture()); }

// (a view of a picture, its camera ready)
uint16_t race_view(Ctx &c, u32 view)
{
    if (!scene_open || LW(view) == 1)           // the mirror is an instrument
        return 0;
    const u32 player = LW(view + 4) & 1;
    SceneView &v = scene.view[player];
    v.there = true;
    v.kind = (s32)LW(CAMERA_KIND + CAMERA_BYTES * player);
    v.at = place_at(view + 8, view + 0x44);
    // it lies on its side for the GTE, whose y goes down
    std::swap(v.at.turn[1], v.at.turn[3]), std::swap(v.at.turn[2], v.at.turn[6]), std::swap(v.at.turn[5], v.at.turn[7]);
    for (int i = 3; i < 6; i++)
        v.at.turn[i] = -v.at.turn[i];
    v.lens = (float)(c.gte.c[26] & 0xFFFF);
    v.x = (float)(s32)c.gte.c[24] / ONE, v.y = (float)(s32)c.gte.c[25] / ONE;
    v.width = (float)gte_width / 4096;
    v.shown_width = v.width * wider;
    if (!scene.cars) {
        const u32 real = std::min(LW(REAL_CARS), 16u);
        for (u32 i = 0; i < real; i++)
            scene.car[i] = place_at(LW(CARS + 4 * i) + 0x98, LW(CARS + 4 * i) + 0xE4);
        const u32 ghost = LW(GHOST_ON) ? LW(GHOST) : 0;
        if (ghost)
            scene.car[real] = place_at(ghost + 0x4C, ghost + 0x58);
        scene.cars = (int)(real + (ghost != 0));
    }
    if (!scene_told && (LW(PLAYERS) != 1 || (scene.view[0].there && scene.view[1].there))) {
        scene_told = true;
        scene.time = port_seconds();
        if (g_fast)
            g_fast->note(scene);
    }
    return owner_of((int)player);
}

// (car, view, ...): the whole of one, and then what is around it: its lights, its shadow
namespace {
struct OfCar {
    uint16_t was = gte_owner;
    OfCar(u32 car)
    {
        for (u32 i = 0; was && i < std::min(LW(CAR_COUNT), (u32)MOST_CARS); i++)
            if (LW(CARS + 4 * i) == car)
                gte_owner = owner_of((was & 0xFF) - 1, (int)i);
    }
    ~OfCar() { gte_owner = was; }
};
}
void T_CarWhole(Ctx &c);
void T_CarRound(Ctx &c);
void N_CarWhole(Ctx &c) { OfCar of(c.r[4]); T_CarWhole(c); }
void N_CarRound(Ctx &c) { OfCar of(c.r[4]); T_CarRound(c); }

// (view, list): rain or snow. A drop is a line from where it was in the picture before, in whole pixels: it stays as it is, as wide as it is shown.
void T_Weather(Ctx &c);
void N_Weather(Ctx &c)
{
    constexpr u32 RAIN = at(0x80126838);
    const int width = gte_width;
    const uint16_t owner = gte_owner;
    if (owner && LW(RAIN) == 1)
        gte_width = (int)std::lround((float)width * wider), gte_owner = 0;
    T_Weather(c);
    gte_width = width, gte_owner = owner;
}

// (whether the game is paused): a picture of the race, of both views if there are two
void T_Picture(Ctx &c);
void N_Picture(Ctx &c)
{
    if (g_fast && !c.r[4] && last_step >= 0)
        return fast_picture(c);
    drew = Drew::USUAL, kept = false;
    const double latest = (double)last_step, a_beat = speed();
    const double steps = std::max(a_beat, 1.0), delay = 0.2 + steps / 2, most_delay = 0.6 + steps;        // so many come at once
    const double now_is = port_moment(), went = std::max(now_is - moment_drawn, 0.0);
    moment += went * BEATS_A_HALF * a_beat;
    moment_drawn = now_is;
    moment += 0.01 * std::min(went, 4.0) * (latest - delay - moment);
    moment = std::min(std::max(moment, latest - most_delay), latest);
    if (!gte_fine || c.r[4] || last_step < 0 || !steps_done()) {
        T_Picture(c);
        return note_drawn(false);
    }
    const u32 count = mover_count();
    // Nothing between what two cameras show, and the cars as they were for the one that is shown: else they would jump.
    s64 first = std::max((s64)std::floor(moment), std::max((s64)0, last_step + 1 - (s64)std::max(movers[0].known, 1u))), last = first;
    while (one_shot(first))
        first--;
    while (last < last_step && one_shot(last + 1))
        last++;
    const double late = std::min(std::max(moment, (double)first), (double)last), early = std::min(std::max(moment - 1, (double)first), (double)last);
    bool moved[2 + 16];
    u32 own[2 + 16][12];
    for (u32 i = 0; i < count; i++) {
        const Mover &m = movers[i];
        double now[12], before[12];
        moved[i] = m.place == mover_place(i) && m.at(late, last_step, now) && m.at(early, last_step, before);
        if (i < 2 && LW(REPLAY_STOPPED))        // the camera can be changed then
            moved[i] = moved[i] && m.stays(last_step);
        for (u32 k = 0; moved[i] && k < 12; k++) {
            own[i][k] = LW(m.word(k));
            SW(m.word(k), (u32)(s32)std::lround((now[k] + before[k]) / 2));
        }
    }
    T_Picture(c);
    note_drawn(moved[0] && moved[2]);
    for (u32 i = 0; i < count; i++)
        for (u32 k = 0; moved[i] && k < 12; k++)
            SW(movers[i].word(k), own[i][k]);
}
