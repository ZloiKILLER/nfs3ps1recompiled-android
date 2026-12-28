// The world and the cars drawn finer, farther and wider than the PS1 could, if the player wants it (g_look in port.h). The game does it all by
// itself; it only gets other limits, longer lists of what may be seen, and more memory.
#include <algorithm>
#include <cmath>
#include <vector>

#include "addresses.h"
#include "gpu.h"
#include "port.h"
#include "psx.h"

Look g_look;
uint16_t race_view(Ctx &c, u32 view);             // a view begins: the owner of what is in it (native_fine.cpp)

namespace {
constexpr u32 PLAYERS = at(0x800F9F54);             // 1: two on a split screen
constexpr u32 VIEW = at(0x80125B50);                // the view being drawn: +84h the block it is in, from +9Ch the distances
constexpr u32 BLOCKS = at(0x800F9224);              // the track's pieces of 48 m each, 0 where one is not loaded
constexpr u32 PLACES = at(0x80126014), BLOCK_COUNT = at(0x80125CCC);
constexpr u32 WANTED = at(0x800F906C);              // a byte for each block: not 0 if it is to be loaded
constexpr u32 GROUPS = at(0x80126018), KEPT = at(0x800F9594);   // the group each is loaded with (16 bits), and the groups that are not to go
constexpr u32 PACKETS[2] = {at(0x80109954), at(0x80109970)};
constexpr u32 PACKET_LIMITS = at(0x80109C70);       // where the world has to stop: for two views, and the same again as an offset
constexpr u32 TABLES[2] = {at(0x80109958), at(0x80109974)};
constexpr u32 DEPTH_SLOTS = at(0x80126124), SHORT_LAST = 0xBB3, SHORT_SLOTS = 0xBC0;
constexpr u32 CAMERA = at(0x800F6F14);              // the camera's matrix, 16.16; the first of each three belongs to the screen's x

// The port's own memory: two rooms for packets, two depth tables (the mirror's part first, then the main view's), and a room for the track's blocks. With each what it stands in for.
// For two players the table has two long parts, the first player's the second.
constexpr u32 PACKET_ROOM = 0x180000, FAR_SLOTS = 0x6000, ALL_SLOTS = SHORT_SLOTS + FAR_SLOTS, TWO_SLOTS = 2 * FAR_SLOTS;       // 8 depths to a metre
struct Room { u32 at, bytes, games_own; };
constexpr u32 SEEN = EXTRA_RAM + 2 * PACKET_ROOM + 8 * TWO_SLOTS, SEEN_BYTES = 12 * 256;     // the list of what is drawn, see N_TrackBlocks()
Room g_rooms[5] = {
    {EXTRA_RAM, PACKET_ROOM, 0},
    {EXTRA_RAM + PACKET_ROOM, PACKET_ROOM, 0},
    {EXTRA_RAM + 2 * PACKET_ROOM, 4 * TWO_SLOTS, 0},
    {EXTRA_RAM + 2 * PACKET_ROOM + 4 * TWO_SLOTS, 4 * TWO_SLOTS, 0},
    {SEEN + SEEN_BYTES, EXTRA_SIZE - 2 * PACKET_ROOM - 8 * TWO_SLOTS - SEEN_BYTES, 0},
};
void stand_in(Room &room, u32 pointer) { room.games_own = LW(pointer), SW(pointer, room.at); }

// How long the depth table is to be for the reach chosen: 0 as the game has it
u32 long_table()
{
    const u32 players = LW(PLAYERS);
    return g_look.reach == 1 || players == 2 ? 0 : players != 1 ? ALL_SLOTS : g_look.both ? TWO_SLOTS : 0;
}
u32 g_reach = 1;                                // g_look.reach for the view being drawn: the mirror's is always the game's own
bool more() { return g_look.detail || g_look.reach > 1 || g_look.wide; }

// Four times as far is 1360 m. The cameras of a replay see more of the track than that, up to 2830 m on the largest one, and there it ended in the
// middle of the view. So in a replay it is all drawn. Not farther than this: the game multiplies distances in 1/16 m, and at 2896 m that is over.
constexpr u32 REPLAY = at(0x80125FBC), WHOLE_TRACK = 2848;
bool whole_track() { return g_reach == 4 && LW(REPLAY) == 2 && LW(PLAYERS) != 1; }

u32 distance(u32 from, u32 to)                  // as 80066000: the square, in 64ths of the square of 1/16 m
{
    s32 x = (s32)(LW(from) - LW(to)) >> 12, z = (s32)(LW(from + 8) - LW(to + 8)) >> 12;
    return (u32)((s64)x * x >> 6) + (u32)((s64)z * z >> 6);
}
constexpr u32 square(u32 metres) { return (metres * 16) * (metres * 16) >> 6; }

// Places relative to the camera have 16 bits, 64 to a metre, which ends at 512 m. The ground and most things are drawn beyond, see far_ground().
constexpr u32 THINGS = square(440);

// Four of the replays' cameras see more than the 90 degrees that the game leaves things out by, up to 98, and at their sides pieces of the track
// were missing. For those the camera's matrix is squeezed by so much more, of 4096, and the GTE stretches what comes out: every test of the game's
// goes by that matrix. 4096 for all others and in a race.
int g_stretch = 4096;
int stretch_for(u32 lens)
{
    constexpr u32 STRAIGHT = 160, SPARE = 4;        // with this lens half the picture is 45 degrees; and a little beside it
    return !lens || lens >= STRAIGHT || !more() ? 4096 : (int)(4096 * (STRAIGHT + SPARE) / lens);
}
u32 squeezed(u32 number, int width)
{
    const s64 all = (s64)(s32)number * width;
    return (u32)(g_stretch == 4096 ? all >> 12 : all / g_stretch);
}

// Whether a block may be in the view, whose sides are at 90 degrees: the game's own test, but for its limit of 128 m to each side
bool in_view(u32 camera, u32 place, u32 block)
{
    float way[3], turned[4][2];
    for (u32 i = 0; i < 3; i++)
        way[i] = (float)(s32)(LW(place + 4 * i) - LW(camera + 4 * i)) / 65536;
    for (u32 corner = 0; corner < 4; corner++)
        for (u32 to = 0; to < 2; to++) {                    // the screen's x and the depth
            turned[corner][to] = 0;
            for (u32 i = 0; i < 3; i++)
                turned[corner][to] += (way[i] + (float)(s32)LW(LW(block) + 0x10 + 12 * corner + 4 * i) / 65536) * (float)(s32)LW(CAMERA + 12 * i + 8 * to) / 65536;
        }
    const auto all = [&](auto outside) { return outside(turned[0]) && outside(turned[1]) && outside(turned[2]) && outside(turned[3]); };
    return !all([](const float *c) { return c[0] > c[1]; }) && !all([](const float *c) { return -c[0] > c[1]; }) && !all([](const float *c) { return c[1] < 0; });
}

// The same for one that is not loaded: only its place is known, so there is something to spare
bool ahead(u32 camera, u32 place)
{
    constexpr float SPARE = 200;
    float turned[2] = {};
    for (u32 to = 0; to < 2; to++)
        for (u32 i = 0; i < 3; i++)
            turned[to] += (float)(s32)(LW(place + 4 * i) - LW(camera + 4 * i)) / 65536 * (float)(s32)LW(CAMERA + 12 * i + 8 * to) / 65536;
    return std::fabs(turned[0]) < turned[1] + SPARE;
}

// What is drawn, from near to far: all that is within reach. The game has a list for each block of what may be seen from there, none of it beyond
// 400 m, with a mark on what is behind a hill, to be left out. By those a piece of the track appears when the camera comes into the next block,
// often in the middle of a wide picture. Drawn all the same, what is behind the hill is behind the hill.
std::vector<u32> all_within(u32 camera, u32 reach)
{
    const u32 count = LW(BLOCK_COUNT), places = LW(PLACES);
    std::vector<std::pair<u32, u32>> found;
    u32 nearest = ~0u, missing = 0;
    const bool whole = whole_track();
    for (u32 b = 0; b < count; b++) {
        const u32 away = distance(places + 12 * b, camera), block = LW(BLOCKS + 4 * b);
        if (away > reach)
            continue;
        SB(KEPT + LH(LW(GROUPS) + 2 * b), 1);
        const u32 turn = block || !whole || ahead(camera, places + 12 * b) ? away : away + square(4000);     // what is seen comes first
        if (!block && turn < nearest)
            nearest = turn, missing = b;
        else if (block && in_view(camera, places + 12 * b, block))
            found.push_back({away, b});
    }
    if (nearest != ~0u)                                     // one at a time: of several the game takes the one with the lowest number
        SB(WANTED + missing, LB(WANTED + missing) | 1);
    std::sort(found.begin(), found.end());
    std::vector<u32> list;
    for (const auto &f : found)
        list.push_back(f.second);
    return list;
}

// The camera's matrix with the screen's x squeezed: all that the game leaves out for lying outside its view of 90 degrees is then left out by
// the wide view, too. The GTE does not have to squeeze (gte_width) what goes through it.
struct Squeezed {
    u32 was[3];
    int width = gte_width;
    Squeezed()
    {
        for (u32 i = 0; i < 3; i++) {
            was[i] = LW(CAMERA + 12 * i);
            SW(CAMERA + 12 * i, (u32)((s64)(s32)was[i] * width >> 12));
        }
        gte_width = 4096;
    }
    ~Squeezed()
    {
        for (u32 i = 0; i < 3; i++)
            SW(CAMERA + 12 * i, was[i]);
        gte_width = width;
    }
};

constexpr u32 GROUND = at(0x800B1F1C), GROUND_END = at(0x800B23CC), THING = at(0x800B24AC), THING_END = at(0x800B2C18);      // who calls the two

// While it lives, the exact points know what was cut off the place, relative to the camera, that the game adds to every vertex
struct Rest {
    Rest(const s32 *place)
    {
        for (u32 i = 0; gte_fine && i < 3; i++)
            gte_rest[i] = (float)(place[i] & 0x3FF) / 1024;
    }
    ~Rest() { gte_rest[0] = gte_rest[1] = gte_rest[2] = 0; }
};

// The ground of a block or a thing, by one of the game's two functions for them: (.., workspace, the block's place relative to the camera). A place too far
// for the 16 bits goes into the matrices instead, whose own part has 32.
void far_ground(Ctx &c, Fn drawn)
{
    const bool ground = c.r[31] - GROUND < GROUND_END - GROUND, thing = c.r[31] - THING < THING_END - THING;
    if (!ground && !thing)
        return drawn(c);
    const u32 view = c.r[19] + 8, place = ground ? LW(PLACES) + 12 * LW(c.r[23]) : c.r[16];     // the caller's registers
    const u32 workspace = c.r[5], offset = c.r[6];
    s32 to[3], most = 0;
    for (u32 i = 0; i < 3; i++) {
        to[i] = (s32)(LW(place + 4 * i) - LW(view + 4 * i));
        most = std::max(most, std::abs(to[i] >> 10));
    }
    bool ours = true;                                       // else it is not that place: a thing that turns has its own in the matrix
    for (u32 i = 0; i < 3; i++)
        ours &= (u16)(to[i] >> 10) == LH(offset + 2 * i);
    if (!ours)
        return drawn(c);
    if (most < 0x6000) {
        Rest rest(to);
        return drawn(c);
    }
    constexpr u32 MATRICES[3] = {0x0C, 0x38, 0x58};         // the camera's, and those of two cars' headlights
    u32 was[3][3], before[2] = {LW(offset), LH(offset + 4)};
    float fine[9], move[3];
    const bool known = gte_fine && gte_fine_now(c.gte, fine);
    for (u32 m = 0; m < 3; m++)
        for (u32 row = 0; row < 3; row++) {
            const u32 matrix = workspace + MATRICES[m], at = matrix + 0x14 + 4 * row;
            s64 sum = 0;
            for (u32 i = 0; i < 3; i++)
                sum += (s64)(s16)LH(matrix + 6 * row + 2 * i) * (to[i] >> 10);
            was[m][row] = LW(at);
            SW(at, was[m][row] + (u32)(sum >> 12));
            if (m == 0) {
                gte_ctc2(c.gte, 5 + (int)row, LW(at));
                move[row] = (float)(s32)was[m][row];
                for (u32 i = 0; known && i < 3; i++)
                    move[row] += fine[3 * row + i] * (float)to[i] / 1024;
            }
        }
    if (known)
        gte_fine_move(c.gte.c + 5, move);
    SW(offset, 0), SH(offset + 4, 0);
    drawn(c);
    SW(offset, before[0]), SH(offset + 4, before[1]);
    for (u32 m = 0; m < 3; m++)
        for (u32 row = 0; row < 3; row++)
            SW(workspace + MATRICES[m] + 0x14 + 4 * row, was[m][row]);
    for (u32 row = 0; row < 3; row++)
        gte_ctc2(c.gte, 5 + (int)row, was[0][row]);
}

// The game's list of what it draws has room for 80 blocks, which is not enough for four times the distance. What takes up most of the picture
// gets the port's longer one; of the game's own the nearest are enough for the lights.
constexpr u32 LIST_MOST = 80;
u32 g_list, g_seen;                             // where the game has its list, 0: it is whole; how many there are in the port's

// (view, list, how many, ..): the list goes from near to far, 12 bytes each with the distance in the second word
void all_seen(Ctx &c, Fn drawn)
{
    if (g_list && c.r[5] == g_list)
        c.r[5] = SEEN, c.r[6] = g_seen;
    drawn(c);
}
void near_things(Ctx &c, Fn drawn)
{
    if (g_reach > 1)
        while ((s32)c.r[6] > 0 && LW(c.r[5] + 12 * (c.r[6] - 1) + 4) > THINGS)
            c.r[6]--;
    drawn(c);
}
}

// (view, list): what of the track is drawn
void T_TrackBlocks(Ctx &c);
void N_TrackBlocks(Ctx &c)
{
    const u32 view = LW(VIEW), block = LW(BLOCKS + 4 * LW(view + 0x84));
    if (!block || g_reach == 1) {
        g_tune.aside = 128u << 16, g_tune.aside_less = 0u - g_tune.aside;
        return T_TrackBlocks(c);
    }
    const u32 entries = LW(block + 0x4C), count = LW(block + 0x50), reach = (LW(view + 0xA0) >> 12) * (LW(view + 0xA0) >> 12) >> 6;
    const std::vector<u32> list = all_within(c.r[4] + 8, reach);
    const u32 room = ((u32)list.size() * 2 + 7) & ~7u;      // on the game's stack, below what it uses itself
    g_tune.aside = 0x7FFF0000, g_tune.aside_less = 0x80010000;
    c.r[29] -= room;
    const u32 longer = c.r[29];
    for (size_t i = 0; i < list.size(); i++)
        SH(longer + 2 * (u32)i, list[i]);
    SW(block + 0x4C, longer);                               // only this function looks at it meanwhile
    SW(block + 0x50, (u32)list.size());
    g_list = c.r[5], c.r[5] = SEEN;
    T_TrackBlocks(c);
    g_seen = c.r[2], c.r[2] = std::min(g_seen, LIST_MOST);
    for (u32 i = 0; i < 3 * c.r[2]; i++)
        SW(g_list + 4 * i, LW(SEEN + 4 * i));
    SW(block + 0x4C, entries);
    SW(block + 0x50, count);
    c.r[29] += room;
}

// (view, ...): the track and what stands on it
void T_TrackView(Ctx &c);
void N_TrackView(Ctx &c)
{
    const u32 limits = LW(VIEW) + 0x9C;                     // of things, of blocks, of the finest form, of the middle one
    const u32 before[4] = {LW(limits), LW(limits + 4), LW(limits + 8), LW(limits + 12)};
    const int width = gte_width;
    if (g_reach > 1) {
        const u32 reach = whole_track() ? WHOLE_TRACK << 16 : before[1] * g_reach;
        SW(limits, reach);                          // the game has it a little farther than the ground: 400 m and 340 m
        SW(limits + 4, reach);
        gte_beyond = true;
    }
    if (g_look.detail) {
        SW(limits + 8, before[1] * g_reach);        // beyond that a piece of 7 m is a pixel of the PS1's: there the middle form will do
        SW(limits + 12, LW(limits + 4));
    }
    if (LW(c.r[4]) != 1)                        // the mirror has a distance of its own, but little of its picture is that far
        gpu_haze_depth((float)(LW(limits + 4) >> 10));
    T_TrackView(c);
    gte_beyond = false, g_list = 0;
    for (u32 i = 0; i < 4; i++)
        SW(limits + 4 * i, before[i]);
    if (gte_width != width) {                               // N_CameraMatrix() was called: the matrix is made anew for each view
        for (u32 i = 0; i < 3; i++)
            SW(CAMERA + 12 * i, (u32)((s64)(s32)LW(CAMERA + 12 * i) * g_stretch / width));
        gte_width = width;
    }
}

// (view, workspace): the matrices of the camera and of the headlights
void T_CameraMatrix(Ctx &c);
void N_CameraMatrix(Ctx &c)
{
    T_CameraMatrix(c);
    if (gte_width == 4096 && g_stretch == 4096)
        return;
    for (u32 i = 0; i < 3; i++)
        SW(CAMERA + 12 * i, squeezed(LW(CAMERA + 12 * i), gte_width));
    gte_width = g_stretch;
}

void T_Ground(Ctx &c);
void N_Ground(Ctx &c) { all_seen(c, T_Ground); }

void T_GroundFar(Ctx &c);
void N_GroundNear(Ctx &c) { far_ground(c, near_road_draw); }
void N_GroundFar(Ctx &c) { far_ground(c, T_GroundFar); }

void T_Things(Ctx &c);
void T_FineThings(Ctx &c);
void T_LitThings(Ctx &c);
void N_Things(Ctx &c) { all_seen(c, T_Things); }
void N_FineThings(Ctx &c) { near_things(c, T_FineThings); }
void N_LitThings(Ctx &c) { near_things(c, T_LitThings); }

// (view, .., .., its place): a light or its glow
void T_Glow(Ctx &c);
void N_Glow(Ctx &c)
{
    if (g_reach > 1)
        for (u32 i = 0; i < 3; i++)
            if (std::abs((s32)(LW(c.r[7] + 4 * i) - LW(c.r[4] + 8 + 4 * i)) >> 10) > 0x7FFF)
                return;                                     // it would come out somewhere else
    if (g_stretch == 4096 || gte_width != g_stretch)
        return T_Glow(c);
    // Its size does not go through the camera's matrix, and is not to be stretched
    u32 was[3];
    for (u32 i = 0; i < 3; i++) {
        was[i] = LW(CAMERA + 12 * i);
        SW(CAMERA + 12 * i, (u32)((s64)(s32)was[i] * g_stretch >> 12));
    }
    gte_width = 4096;
    T_Glow(c);
    gte_width = g_stretch;
    for (u32 i = 0; i < 3; i++)
        SW(CAMERA + 12 * i, was[i]);
}

// Smoke, sparks and the like
void T_Particles(Ctx &c);
void N_Particles(Ctx &c)
{
    if (gte_width == 4096)
        return T_Particles(c);
    Squeezed squeezed;
    T_Particles(c);
}

// Once in each picture: asks for a group of the track's blocks, and puts one of its blocks into its place when it is read. That made eight pictures
// for a group, and in the first seconds of a replay most of the track was not there yet. In a race it stays as it is.
void T_LoadBlocks(Ctx &c);
void N_LoadBlocks(Ctx &c)
{
    static const Fn put_one = psx_lookup(at(0x8007A63C));   // 0: none is waiting
    if (g_look.reach == 4 && LW(REPLAY) == 2 && LW(PLAYERS) != 1)
        for (c.r[2] = 1; c.r[2];)
            put_one(c);
    T_LoadBlocks(c);
}

// (view): how each car is drawn: its distance and depth, in which form, or that it is out of sight
void T_CarsInSight(Ctx &c);
void N_CarsInSight(Ctx &c)
{
    const u32 across = c.r[4] + 0x14;                       // the direction of the screen's x
    const u32 was[3] = {LW(across), LW(across + 4), LW(across + 8)};
    if (gte_width != 4096 || g_stretch != 4096)
        for (u32 i = 0; i < 3; i++)
            SW(across + 4 * i, squeezed(was[i], gte_width));
    T_CarsInSight(c);
    for (u32 i = 0; i < 3; i++)
        SW(across + 4 * i, was[i]);
}

// (depth of the finest form, of the middle one): puts down for each car in which form it is drawn, -1 if not at all
void T_CarForms(Ctx &c);
void N_CarForms(Ctx &c)
{
    constexpr u32 CARS = at(0x80125F98), FORM = at(0x80127080), RACING = at(0x80125FBC);
    T_CarForms(c);
    if (!g_look.detail)
        return;
    // for two players the game has no room for the finest form of the cars: 80097278 has not kept it
    const s32 finest = LW(PLAYERS) == 1 && LW(RACING) != 2;
    for (u32 i = 0; i < LW(CARS); i++)
        if ((s32)LW(FORM + 0x1C * i) > finest)
            SW(FORM + 0x1C * i, finest);
}

// (view, 0 for the first): its part of the depth table has to be used as far as it goes
void T_View(Ctx &c);
void N_View(Ctx &c)
{
    g_reach = (LW(DEPTH_SLOTS) == ALL_SLOTS && !c.r[5]) || LW(DEPTH_SLOTS) == TWO_SLOTS ? g_look.reach : 1;
    g_tune.depth_last = g_reach > 1 ? FAR_SLOTS - 10 : SHORT_LAST;
    g_tune.depth_last_less = 0u - g_tune.depth_last;
    g_tune.car_range = g_reach > 1 ? 400u << 16 : 200u << 16;
    g_tune.car_range_two = g_reach > 1 ? 400u << 16 : 150u << 16;
    gpu_wide_view(LW(c.r[4]) == 1);             // the kind of the view: 1 is the mirror
    g_stretch = LW(c.r[4]) == 1 ? 4096 : stretch_for(c.gte.c[26] & 0xFFFF);
    gte_fine_forget();
    gte_owner = race_view(c, c.r[4]);
    T_View(c);
    gte_owner = 0;
}

// Makes the two depth tables and the two rooms for packets, the latter of what is free of the console's memory: with all in its finest form and
// twice as far that could be too little. The game's own stay taken, so that its memory looks as it always does.
void T_DrawMemory(Ctx &c);
void N_DrawMemory(Ctx &c)
{
    const u32 longer = long_table();
    g_tune.fine_things = g_look.detail ? 0x7FFFFFFF : 0x6400;
    T_DrawMemory(c);
    if (!more())
        return;
    for (u32 i = 0; i < 2; i++) {
        stand_in(g_rooms[i], PACKETS[i]);
        if (longer)
            stand_in(g_rooms[2 + i], TABLES[i]);
    }
    if (longer)
        SW(DEPTH_SLOTS, longer);
    // the shares of the views as the game has them
    const bool split = LW(PLAYERS) == 1;
    const u32 first = split ? PACKET_ROOM / 2 : PACKET_ROOM / 100 * 70, second = PACKET_ROOM / 100 * 30;
    SW(PACKET_LIMITS, first - 0x3400);
    SW(PACKET_LIMITS + 4, split ? 0 : second - 0x3400);
    SW(PACKET_LIMITS + 8, split ? first - 0x3400 : 0);
    SW(PACKET_LIMITS + 12, 0);
}

// (bytes, how many pieces): the store the track's blocks are loaded into. Without room the game leaves a block out.
void T_BlockStore(Ctx &c);
void N_BlockStore(Ctx &c)
{
    constexpr u32 STORE = at(0x800F6874), PIECES = at(0x800F6878), FREE = at(0x800F688C), COUNT = at(0x800F6880);
    const u32 pieces = 256;                                 // the whole track, if it comes to that
    T_BlockStore(c);
    if (g_look.reach == 1)
        return;
    stand_in(g_rooms[4], STORE);
    const u32 room = g_rooms[4].at, bytes = g_rooms[4].bytes - pieces * 20;
    for (u32 i = 0; i < pieces; i++)
        SW(room + 20 * i + 8, 0);
    const u32 whole[5] = {room + pieces * 20, bytes, 1, 0xFFFFFFFF, 0};
    for (u32 i = 0; i < 5; i++)
        SW(room + 4 * i, whole[i]);
    SW(PIECES, room);
    SW(FREE, bytes);
    SW(COUNT, pieces);
}

// (address): gives memory back. For the port's own that is what it stands in for.
void T_GiveBack(Ctx &c);
void N_GiveBack(Ctx &c)
{
    for (const Room &room : g_rooms)
        if (c.r[4] - room.at < room.bytes) {
            c.r[4] = room.games_own;
            break;
        }
    T_GiveBack(c);
}
