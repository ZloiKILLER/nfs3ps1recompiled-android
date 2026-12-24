// The ground near the camera, the part of the drawing that takes the most time: the game's own function (800AFB5C) written anew. It leaves the
// same in memory, in the GTE and in the packets to the last bit; near_road_check() holds the two against each other. What it saves: a corner
// belongs to about 2.6 quadrangles, and the game projects it for each of them; here it is projected once. And exact points (psx.h) are only
// carried where there are any: a word that never is one keeps what was noted for it before, and nobody asks.
#include <algorithm>
#include <cstring>
#include <vector>

#include "addresses.h"
#include "ops.h"
#include "port.h"
#include "psx.h"

void T_GroundNear(Ctx &c);

namespace {
constexpr u32 LIGHTS = at(0x8012615C), HEADLIGHTS = at(0x80125BA0);     // not 0: corners are lit one by one, and by another car's lights too
constexpr u32 OWN_STACK = at(0x80126160), OTHER_STACK = at(0x8012616C); // 1: the stack is in the scratchpad now; the one that is not in use
constexpr u32 BEATS = at(0x801083B8);                                   // the clock of the textures that change
constexpr u32 FIRST_SLOT = at(0x80126108), SLOTS = at(0x8012610C);      // of the view's part of the depth table

// The caller's work area, in the scratchpad
enum : u32 { TABLE = 0, PACKET = 4, PACKET_END = 8, CAMERA = 0x0C, MIRRORED = 0x2C, LIGHT = 0x38, OTHER_LIGHT = 0x58, PIECE_CODE = 0xA8, PIECE_SLOT = 0x230,
             DEPTH = 0x234, PLACE = 0x238, TURNED = 0x258, LIT = 0x298, OTHER_LIT = 0x2D8, HAZE = 0x318, POINT = 0x31C };
// The corners go round the quadrangle; the GPU wants the third and the fourth the other way round
constexpr u32 POINTS[4] = {POINT, POINT + 4, POINT + 12, POINT + 8};    // in the work area
constexpr u32 PACKET_BYTES = 0x34;

struct Corner {
    u32 round = 0;                                  // the call it was projected in
    u32 xy, z;                                      // the place, 16 bits each; above z the colour
    u32 beside;                                     // where it is outside of the view: a bit each
    u32 d[4], mac[4], ir[4], sz, sxy, flag;         // what the GTE had then
    Exact exact;
};
enum : u32 { RIGHT = 1, LEFT = 2, BEHIND = 4 };     // RIGHT: it is not beyond the right side; LEFT the same; BEHIND: it is
Corner g_corners[256];
u32 g_round;

void project(Gte &g, Corner &k, u32 place, u32 offset)
{
    const u32 xy = LW(place), z = LW(place + 4);
    k.xy = ((xy & 0xFFFF) + LH(offset) & 0xFFFF) | ((xy >> 16) + LH(offset + 2)) << 16;
    k.z = (z & 0xFFFF0000) | ((z + LH(offset + 4)) & 0xFFFF);
    gte_mtc2(g, 0, k.xy);
    gte_mtc2(g, 1, k.z);
    gte_one<0x180001>(g);
    k.d[0] = g.d[0], k.d[1] = g.d[1];
    memcpy(k.ir, g.d + 8, sizeof k.ir);
    memcpy(k.mac, g.d + 24, sizeof k.mac);
    k.sxy = g.d[14], k.sz = g.d[19], k.flag = g.c[31], k.exact = g.exact[2];
    const s32 x = (s32)k.mac[1], depth = (s32)k.mac[3];
    k.beside = (x < depth ? RIGHT : 0) | ((s32)(0u - k.mac[1]) < depth ? LEFT : 0) | (depth < 0 ? BEHIND : 0);
    k.round = g_round;
}
// The GTE as it is when these four have just been projected one after the other
void load(Gte &g, const Corner *const *q)
{
    const Corner &last = *q[3];
    g.d[0] = last.d[0], g.d[1] = last.d[1];
    memcpy(g.d + 8, last.ir, sizeof last.ir);
    memcpy(g.d + 24, last.mac, sizeof last.mac);
    for (int i = 0; i < 4; i++)
        g.d[16 + i] = q[i]->sz;
    for (int i = 0; i < 3; i++)
        g.d[12 + i] = q[1 + i]->sxy, g.exact[i] = q[1 + i]->exact;
    g.c[31] = last.flag;
}
void load_matrix(Gte &g, u32 from, bool with_place)
{
    for (int i = 0; i < (with_place ? 8 : 5); i++)
        gte_ctc2(g, i, LW(from + 4 * i));
}
void lit(Gte &g, u32 work, u32 matrix, u32 to)      // the corners as one of the headlights sees them
{
    load_matrix(g, work + matrix, true);
    for (u32 i = 0; i < 4; i++) {
        gte_mtc2(g, 0, LW(work + PLACE + 8 * i));
        gte_mtc2(g, 1, LW(work + PLACE + 8 * i + 4));
        gte_one<0x480012>(g);
        for (u32 n = 0; n < 3; n++)
            SW(work + to + 16 * i + 4 * n, gte_mfc2(g, 25 + (int)n));
    }
}
void put_point(u32 a, const Corner &k)              // a word that is a point on the screen, and the exact one
{
    SW(a, k.sxy);
    if (ScreenPoint *p = gte_points ? psx_point(a) : nullptr)
        *p = {k.sxy, k.exact};
}
void put_colour(u32 a, u32 z)                       // the 15 bits above z, 8 for each part; the fourth byte stays
{
    const u32 colour = z >> 16;
    SB(a, colour >> 7 & 0xF8), SB(a + 1, colour >> 2 & 0xF8), SB(a + 2, colour << 3 & 0xF8);
}

// (what is drawn, work area, the block's place relative to the camera, not 0: the place in the matrices is to be left alone)
void near_road(Ctx &c)
{
    Gte &g = c.gte;
    const u32 what = c.r[4], work = c.r[5], offset = c.r[6], keep_place = c.r[7];
    u32 saved[10];
    memcpy(saved, c.r + 16, 8 * 4), saved[8] = c.r[30], saved[9] = c.r[31];
    const u32 stack = c.r[29], frame = stack - 0xB8;
    c.r[29] = frame;
    for (u32 i = 0; i < 10; i++)
        SW(frame + 0x90 + 4 * i, saved[i]);
    const u32 corners = LW(what + 8), count = LW(what + 0x18), slot = LW(what + 0x20), textures = LW(what + 0x28);
    SW(frame + 0x30, what), SW(frame + 0x38, offset), SW(frame + 0x40, keep_place);
    SW(frame + 0x48, corners), SW(frame + 0x50, count), SW(frame + 0x58, slot), SW(frame + 0x60, textures), SW(frame + 0x68, 0);
    c.r[16] = work, c.r[30] = 0xF8;

    static const Fn light = psx_lookup(at(0x800B6854)), other_light = psx_lookup(at(0x800B68E8)), pieces = psx_lookup(at(0x800B1168));
    const Corner *q[4];
    bool stale = false;                             // the GTE has not got the corners q[] yet
    const auto new_matrix = [&](const u32 *was) {   // it is as a rule the one from before
        if (memcmp(was, g.c, 8 * 4))
            g_round++;
    };
    g_round++;
    u32 face = LW(what + 0x1C);
    const auto quadrangle = [&] {
        if (LW(work + PACKET) >= LW(work + PACKET_END))
            return;
        const u32 first = LH(face + 2), second = LH(face + 4), numbers[4] = {first >> 8, first & 0xFF, second >> 8, second & 0xFF};
        u32 some = 0, all = BEHIND;
        for (u32 i = 0; i < 4; i++) {
            Corner &k = g_corners[numbers[i]];
            if (k.round != g_round)
                project(g, k, corners + 8 * numbers[i], offset);
            q[i] = &k;
            SW(work + PLACE + 8 * i, k.xy), SW(work + PLACE + 8 * i + 4, k.z);
            for (u32 to = 0; to < 3; to++)
                SW(work + TURNED + 16 * i + 4 * to, k.mac[1 + to]);
            some |= k.beside, all &= k.beside;
        }
        put_point(work + POINT, *q[0]);
        c.r[17] = q[2]->mac[3];                     // what an interrupt finds there, and puts onto its stack
        stale = true;
        if (!(some & RIGHT) || !(some & LEFT) || all)
            return;

        load(g, q), stale = false;
        SW(work + HAZE, g.d[8]);
        gte_one<0x168002E>(g);                      // the middle depth
        const u32 depth = g.d[7], entry = textures + 8 * LH(face), kind = LW(entry), marks = LB(kind + 2);
        u32 texture = LW(entry + 4);
        SW(work + DEPTH, depth);
        for (u32 i = 1; i < 4; i++)
            put_point(work + POINTS[i], *q[i]);
        if (marks & 4) {                            // it changes
            u32 past, step, beat;
            op_div(LW(BEATS), LB(kind + 8), past, step);
            op_div(step, (u32)(s32)(s8)LB(kind + 7), beat, step);
            texture += beat << 4;
        }
        const bool both_sides = !(marks & 0x40);
        c.r[17] = marks, c.r[18] = both_sides, c.r[22] = face, c.r[23] = texture;

        const bool lights = LW(LIGHTS);
        u32 matrix[8];
        memcpy(matrix, g.c, sizeof matrix);
        if (lights) {
            lit(g, work, LIGHT, LIT);
            if (LW(HEADLIGHTS))
                lit(g, work, OTHER_LIGHT, OTHER_LIT);
            load_matrix(g, work + CAMERA, true);
            new_matrix(matrix);
        }

        // Near the camera it is drawn in pieces
        const auto near_by = [&] {
            s32 least = (s32)q[0]->mac[3];
            for (u32 i = 1; i < 4; i++)
                least = std::min(least, (s32)q[i]->mac[3]);
            return (s32)((u32)least << 2) < 2049;
        };
        if ((s32)depth < (s32)g_tune.split_ground && near_by()) {
            SW(work + PIECE_CODE, LH(texture + 0xE) | 0x3C);
            SW(work + PIECE_SLOT, slot);
            if (gte_fine) {                         // the pieces' exact points are found by the corners': these have to be the latest put down
                const Gte now = g;
                for (const Corner *k : q)
                    gte_mtc2(g, 0, k->xy), gte_mtc2(g, 1, k->z), gte_one<0x180001>(g);
                g = now;
            }
            gte_ctc2(g, 0, 0x1000), gte_ctc2(g, 1, 0), gte_ctc2(g, 2, 0x1000), gte_ctc2(g, 3, 0), gte_ctc2(g, 4, 0x1000);
            if (!keep_place)
                gte_ctc2(g, 5, 0), gte_ctc2(g, 6, 0), gte_ctc2(g, 7, 0);
            const bool own = LW(OWN_STACK);
            if (own)
                c.r[29] = LW(OTHER_STACK), SW(OTHER_STACK, frame), SW(OWN_STACK, 0);
            c.r[4] = texture, c.r[5] = both_sides, c.r[6] = work, c.r[31] = own ? at(0x800B01CC) : at(0x800B020C);
            pieces(c);
            if (own) {
                const u32 other = c.r[29];
                c.r[29] = LW(OTHER_STACK), SW(OTHER_STACK, other), SW(OWN_STACK, 1);
            }
            load_matrix(g, work + CAMERA, !keep_place);
            new_matrix(matrix);
            return;
        }

        if (!both_sides) {                          // which side is seen
            gte_one<0x1400006>(g);
            const u32 area = g.d[24];
            if ((s32)(LW(work + MIRRORED) == 1 ? 0u - area : area) < 0)
                return;
        }
        const u32 at_slot = (u32)((s32)depth >> 1) + slot;
        SW(work + DEPTH, at_slot);
        if ((s32)at_slot < 0 || (s32)(LW(SLOTS) - 3) < (s32)at_slot)
            return;
        const u32 packet = LW(work + PACKET), list = LW(work + TABLE) + 4 * (at_slot + LW(FIRST_SLOT)), next = LW(list);
        SW(work + PACKET, packet + PACKET_BYTES);
        SW(packet, (next & 0xFFFFFF) | 0x0C000000);
        SW(list, (next & 0xFF000000) | (packet & 0xFFFFFF));
        put_point(packet + 8, *q[0]);
        put_point(packet + 0x14, *q[1]);
        put_point(packet + 0x20, *q[3]);
        put_point(packet + 0x2C, *q[2]);
        c.r[17] = packet;
        if (LH(face) & 0x8000) {
            // without shade
        } else if (lights) {
            constexpr u32 LIT_BY[4] = {0, 0x10, 0x30, 0x20};
            for (u32 i = 0; i < 4; i++)
                c.r[21 - i] = packet + 4 + 12 * i, c.r[4] = work + LIT + LIT_BY[i], c.r[5] = packet + 4 + 12 * i, light(c);
            if (LW(HEADLIGHTS))
                for (u32 i = 0; i < 4; i++)
                    c.r[4] = work + OTHER_LIT + LIT_BY[i], c.r[5] = packet + 4 + 12 * i, other_light(c);
        } else {                                    // the colours go into the haze; the third by itself, then the other three
            gte_mtc2(g, 8, LW(work + HAZE));
            put_colour(frame + 0x18, q[2]->z);
            gte_mtc2(g, 6, LW(frame + 0x18));
            gte_one<0x780010>(g);
            put_colour(frame + 0x18, q[0]->z);
            put_colour(frame + 0x20, q[1]->z);
            put_colour(frame + 0x28, q[3]->z);
            SW(packet + 0x28, g.d[22]);
            for (u32 i = 0; i < 3; i++)
                gte_mtc2(g, 20 + (int)i, LW(frame + 0x18 + 8 * i));
            gte_mtc2(g, 6, LW(frame + 0x28));
            gte_one<0xF8002A>(g);
            for (u32 i = 0; i < 3; i++)
                SW(packet + 4 + 12 * i, g.d[20 + i]);
        }
        SB(packet + 7, LB(texture + 0xE) | 0x3C);
        for (u32 i = 0; i < 4; i++)
            SW(packet + 0xC + 12 * i, LW(texture + 4 * i));
    };
    for (u32 n = 0; (s32)n < (s32)count; n++) {
        quadrangle();
        face += 6;
        if (psx_due()) {
            if (stale)
                load(g, q), stale = false;
            SW(frame + 0x68, n + 1), c.r[22] = face;
            psx_poll(c);
        }
    }
    if (stale)
        load(g, q);
    SW(frame + 0x68, (s32)count > 0 ? count : 0);
    memcpy(c.r + 16, saved, 8 * 4), c.r[30] = saved[8], c.r[31] = saved[9];
    c.r[29] = stack;
}

int g_checked = -1;                                 // how many calls the two were held against each other in, -1: not asked for

// What races seldom have, put into the state that both begin from
constexpr int RARE = 9;
void make_rare(Ctx &c, int which)
{
    const u32 what = c.r[4], work = c.r[5];
    const auto turn = [](u32 a) { SW(a, LW(a) != 1); };
    switch (which) {
    case 1: return turn(LIGHTS);
    case 2:                                         // the other car is where the camera is
        for (u32 i = 0; i < 32; i += 4)
            SW(work + OTHER_LIGHT + i, LW(work + CAMERA + i));
        return SW(LIGHTS, 1), SW(HEADLIGHTS, 1);
    case 3: return turn(work + MIRRORED);
    case 4: return SW(work + PACKET_END, LW(work + PACKET) + 5 * PACKET_BYTES);
    case 5: c.r[7] = !c.r[7]; return SW(work + CAMERA + 0x14, LW(work + CAMERA + 0x14) + 50), SW(LIGHTS, 1);   // the matrix changes on the way
    case 6: return SW(OTHER_STACK, c.r[29]), SW(OWN_STACK, 0), c.r[29] = 0x801FF000, void();
    case 7:                                         // to be seen from both sides or not
        for (u32 n = 0; n < LW(what + 0x18); n++) {
            const u32 kind = LW(LW(what + 0x28) + 8 * LH(LW(what + 0x1C) + 6 * n));
            if (n % 2)
                SB(kind + 2, LB(kind + 2) ^ 0x40);
        }
        return;
    case 8: return SW(SLOTS, LW(what + 0x20) + 100 + g_checked % 400);         // much is too far
    }
}

// The game's function and this one from the same state, and what they leave behind; every second time from a made one. The game goes on with
// what this one does.
void both(Ctx &c)
{
    static std::vector<u8> before(sizeof g_memory), after(sizeof g_memory);
    const struct { u32 at, size; } PARTS[] = {{0, RAM_SIZE}, {0x800000, 0x400}, {0xC00000, EXTRA_SIZE}};
    const auto copy = [&](u8 *to, const u8 *from) {
        for (const auto &p : PARTS)
            memcpy(to + p.at, from + p.at, p.size);
    };
    const int due = g_due.exchange(0);              // else the beat would come in one of them
    const Ctx start = c;
    copy(before.data(), g_memory);
    const int rare = g_checked % 2 ? g_checked / 2 % RARE : 0;
    make_rare(c, rare);
    T_GroundNear(c);
    const Ctx theirs = c;
    copy(after.data(), g_memory), copy(g_memory, before.data());
    c = start;
    make_rare(c, rare);
    near_road(c);
    for (const auto &p : PARTS)
        if (memcmp(after.data() + p.at, g_memory + p.at, p.size))
            for (u32 a = p.at; a < p.at + p.size; a++)
                if (after[a] != g_memory[a])
                    psx_fatal(&c, "near road, call %d (%d): %06X has %02X, not %02X", g_checked, rare, a, g_memory[a], after[a]);
    for (int i = 0; i < 32; i++) {
        if (theirs.gte.d[i] != c.gte.d[i] || theirs.gte.c[i] != c.gte.c[i])
            psx_fatal(&c, "near road, call %d (%d): the GTE's %d are %08X %08X, not %08X %08X", g_checked, rare, i, c.gte.d[i], c.gte.c[i], theirs.gte.d[i], theirs.gte.c[i]);
        if (i >= 16 && i != 24 && i != 25 && theirs.r[i] != c.r[i])         // the others are free for a function to change, and no caller looks
            psx_fatal(&c, "near road, call %d (%d): r%d is %08X, not %08X", g_checked, rare, i, c.r[i], theirs.r[i]);
    }
    if (memcmp(theirs.gte.exact, c.gte.exact, sizeof c.gte.exact))
        psx_fatal(&c, "near road, call %d (%d): other exact points", g_checked, rare);
    if (rare) {
        copy(g_memory, before.data());
        c = start;
        near_road(c);
    }
    g_due |= due;
    g_checked++;
}
}

int near_road_check(bool on)
{
    const int count = std::max(g_checked, 0);
    g_checked = on ? 0 : -1;
    return count;
}
void near_road_draw(Ctx &c)
{
    if (g_near_road)
        g_checked < 0 ? near_road(c) : both(c);
    else
        T_GroundNear(c);
}
