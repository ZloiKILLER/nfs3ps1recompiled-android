// The translated code against an interpreter of the original instructions.
//   difftest <image.bin> <runs per function> <shard> <shards> [seed] [function]
// Every function runs from random registers over random memory, first interpreted, then translated; registers, memory, GTE and the
// accesses to hardware have to be the same. A run is dropped if the interpreter gets where no real run goes: an address that is not
// code, a write over the code, a return to a place other than the call's, too many instructions.
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "psx.h"
#include "untouched.inc"                         // the functions the port replaces are checked as well

// ---- the machine around the code, the same for both ---------------------------
std::atomic<int> g_due{1};
static u32 g_log, g_events;                     // a hash of what the code asked the hardware for
static u64 g_polls;
static bool g_interpreting, g_scramble;
static jmp_buf g_escape;
static char g_why[256];

static u32 mix(u32 h, u32 v)
{
    h = (h ^ v) * 0x9E3779B1;
    return h ^ h >> 15;
}
static u32 event(u32 a, u32 b, u32 d) { return g_events++, g_log = mix(mix(mix(g_log, a), b), d); }

void psx_fatal(const Ctx *, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(g_why, sizeof g_why, format, args);
    va_end(args);
    longjmp(g_escape, 1);
}
void psx_poll(Ctx &c)
{
    if (++g_polls > 20000000 && !g_interpreting)
        psx_fatal(&c, "does not end");
    // It sees every register as it is at that point, and what it changes the code goes on with. The interpreter calls it at the same
    // points: at every jump back.
    u32 h = mix(c.hi, c.lo);
    for (int r = 1; r < 32; r++)
        h = mix(h, c.r[r]);
    event(10, h, (u32)g_polls);
    if (g_scramble && g_polls % 2)
        c.r[1 + h % 25] ^= h >> 8 & 0xFF, c.lo ^= 1;
}
u32 psx_io_read(u32 a, int size) { return event(1, a, size); }
void psx_io_write(u32 a, u32 v, int size) { event(2 + size, a, v); }
void psx_bios(Ctx &c, u32 table) { c.r[2] = event(table, c.r[9], c.r[4]) & 0xFF; }
void psx_syscall(Ctx &c, u32 pc) { c.r[2] = event(7, pc, c.r[4]) & 1; }
void psx_break(Ctx &c, u32 pc) { psx_fatal(&c, "break at %08X", pc); }
u32 psx_mfc0(Ctx &c, int reg) { return c.cop0[reg]; }
void psx_mtc0(Ctx &c, int reg, u32 v) { event(8, reg, v), c.cop0[reg] = v; }
void psx_rfe(Ctx &c) { event(9, c.cop0[12], 0); }

// ---- the program ---------------------------------------------------------------
struct Range { u32 lo, hi; };
static std::vector<Range> g_code, g_fixed;      // code; code and jump tables: what must not be written
static std::vector<u8> g_is_code, g_is_fixed, g_is_table_jump, g_goes_back, g_covered;      // by word of RAM

static u32 slot(u32 a) { return (a & (RAM_SIZE - 1)) / 4; }
static bool in_ram(u32 a) { return (a & 0x1FFFFFFF) < 0x800000; }
static bool is_code(u32 a) { return (a >> 21) == (0x80000000 >> 21) && !(a & 3) && g_is_code[slot(a)]; }

static void load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        fprintf(stderr, "difftest: no %s\n", path), exit(2);
    auto word = [&] { u32 v = 0; if (fread(&v, 4, 1, f) != 1) exit(2); return v; };
    g_is_code.resize(RAM_SIZE / 4), g_is_fixed.resize(RAM_SIZE / 4), g_is_table_jump.resize(RAM_SIZE / 4), g_goes_back.resize(RAM_SIZE / 4), g_covered.resize(RAM_SIZE / 4);
    for (u32 n = word(); n; n--) {
        u32 a = word(), size = word();
        if (fread(g_ram + (a & (RAM_SIZE - 1)), 1, size, f) != size)
            exit(2);
    }
    for (u32 n = word(); n; n--)
        for (u32 a = word(), hi = word(); a < hi; a += 4)
            g_is_code[slot(a)] = g_is_fixed[slot(a)] = 1;
    for (u32 n = word(); n; n--)
        g_is_fixed[slot(word())] = 1;
    for (u32 n = word(); n; n--)
        g_is_table_jump[slot(word())] = 1;
    for (u32 n = word(); n; n--)
        g_goes_back[slot(word())] = 1;
    fclose(f);
}

// ---- the interpreter -------------------------------------------------------------
constexpr u32 END = 0x00ABCDE0;                 // the return address a run starts with

struct Interpreter {
    Ctx c;
    u32 pc, next;
    int load_reg = 0;                           // a loaded value waits here for one instruction
    u32 load_value = 0;
    struct Call { u32 back, function; };
    std::vector<Call> calls;
    u32 function = 0;                           // the entry the code last went over, in this call
    int poll = 0;                               // 2 at a jump back, 1 after its delay slot
    std::vector<u32> path;
    const char *drop = nullptr;

    u32 mem(u32 a, u32 size, bool write)
    {
        // An unaligned access would be an exception on the PS1. Here both sides take the address without its low bits, so that a
        // run from random registers gets further.
        if (write && in_ram(a) && g_is_fixed[slot(a & ~(size - 1))])
            drop = "write over the code";
        if (write && (a & 0x1FFFFFFF) - (EXTRA_RAM & 0x1FFFFFFF) < EXTRA_SIZE)
            drop = "write to the port's own memory";        // which the PS1 does not have, and which is not put back between the runs
        return a;
    }
    // Where control goes by a jump that is a call, a return or neither.
    void enter(u32 target, bool call, u32 back)
    {
        if (call)
            calls.push_back({back, function});
        if (calls.size() > 400)
            drop = "calls too deep";
        else if (target != 0xA0 && target != 0xB0 && target != 0xC0 && !psx_lookup(target))
            drop = "call of no function";
    }

    bool run(u32 entry, u32 limit)
    {
        pc = entry, next = entry + 4;
        calls.assign(1, {END, 0}), function = entry, poll = 0;
        path.clear();
        for (u32 n = 0; n < limit; n++) {
            if (pc == 0xA0 || pc == 0xB0 || pc == 0xC0) {
                settle();
                psx_bios(c, pc);
                back(c.r[31]);
                if (drop)
                    return false;
                pc = c.r[31], next = pc + 4;
            }
            if (pc == END && calls.empty())
                return settle(), true;
            if (!is_code(pc))
                return drop = "left the code", false;
            if (psx_lookup(pc))
                function = pc;
            path.push_back(slot(pc));
            step(LW(pc));
            if (drop)
                return false;
            if (poll && !--poll && psx_due())
                settle(), psx_poll(c);
        }
        drop = "too many instructions";
        return false;
    }
    void settle()
    {
        if (load_reg)
            c.r[load_reg] = load_value;
        load_reg = 0;
    }
    void back(u32 target)
    {
        if (calls.empty() || calls.back().back != target)
            drop = "return to another place";
        else
            function = calls.back().function, calls.pop_back();
    }

    // The translation polls at a jump back, unless it leads into another function.
    void back_edge(u32 here, u32 target)
    {
        if (target <= here && (target == function || !psx_lookup(target)))
            poll = 2;
    }

    void step(u32 w)
    {
        u32 here = pc, op = w >> 26, rs = w >> 21 & 31, rt = w >> 16 & 31, rd = w >> 11 & 31, sa = w >> 6 & 31, imm = w & 0xFFFF;
        s32 simm = (s16)imm;
        u32 s = c.r[rs], t = c.r[rt], a = s + (u32)simm, branch = here + 4 + ((u32)simm << 2);
        int out = 0, loaded = 0;                // the register this instruction writes at once, or after the next one
        u32 v = 0;
        pc = next, next = pc + 4;
        auto now = [&](u32 reg, u32 value) { out = (int)reg, v = value; };
        auto later = [&](u32 reg, u32 value) { loaded = (int)reg, v = value; };
        auto go = [&](bool taken) { if (taken) next = branch, back_edge(here, branch); };
        switch (op) {
        case 0:
            switch (w & 63) {
            case 0: now(rd, t << sa); break;
            case 2: now(rd, t >> sa); break;
            case 3: now(rd, (u32)((s32)t >> sa)); break;
            case 4: now(rd, t << (s & 31)); break;
            case 6: now(rd, t >> (s & 31)); break;
            case 7: now(rd, (u32)((s32)t >> (s & 31))); break;
            case 8:
                next = s;
                if (rs == 31)
                    back(s);
                else if (g_is_table_jump[slot(here)])
                    drop = is_code(s) ? drop : "left the code", poll = g_goes_back[slot(here)] ? 2 : 0;
                else
                    enter(s, false, 0);
                break;
            case 9: next = s, now(rd, here + 8), enter(s, true, here + 8); break;
            case 12: settle(), psx_syscall(c, here); break;
            case 13: drop = "break"; break;
            case 16: now(rd, c.hi); break;
            case 17: c.hi = s; break;
            case 18: now(rd, c.lo); break;
            case 19: c.lo = s; break;
            case 24: { s64 p = (s64)(s32)s * (s64)(s32)t; c.lo = (u32)p, c.hi = (u32)(p >> 32); break; }
            case 25: { u64 p = (u64)s * (u64)t; c.lo = (u32)p, c.hi = (u32)(p >> 32); break; }
            case 26: {
                s64 n = (s32)s, m = (s32)t;     // in 64 bits -80000000h / -1 is an ordinary division
                if (m)
                    c.lo = (u32)(n / m), c.hi = (u32)(n % m);
                else
                    c.lo = n >= 0 ? 0xFFFFFFFF : 1, c.hi = s;
                break;
            }
            case 27: c.lo = t ? s / t : 0xFFFFFFFF, c.hi = t ? s % t : s; break;
            case 32: case 33: now(rd, s + t); break;
            case 34: case 35: now(rd, s - t); break;
            case 36: now(rd, s & t); break;
            case 37: now(rd, s | t); break;
            case 38: now(rd, s ^ t); break;
            case 39: now(rd, ~(s | t)); break;
            case 42: now(rd, (s32)s < (s32)t ? 1 : 0); break;
            case 43: now(rd, s < t ? 1 : 0); break;
            default: drop = "not an instruction";
            }
            break;
        case 1: {
            bool taken = rt & 1 ? (s32)s >= 0 : (s32)s < 0;
            if (rt & 16) {
                now(31, here + 8);
                if (taken)
                    enter(branch, true, here + 8), next = branch;
            } else {
                go(taken);
            }
            break;
        }
        case 2: next = (pc & 0xF0000000) | (w & 0x3FFFFFF) << 2, back_edge(here, next); break;
        case 3: next = (pc & 0xF0000000) | (w & 0x3FFFFFF) << 2, now(31, here + 8), enter(next, true, here + 8); break;
        case 4: go(s == t); break;
        case 5: go(s != t); break;
        case 6: go((s32)s <= 0); break;
        case 7: go((s32)s > 0); break;
        case 8: case 9: now(rt, a); break;
        case 10: now(rt, (s32)s < simm); break;
        case 11: now(rt, s < (u32)simm); break;
        case 12: now(rt, s & imm); break;
        case 13: now(rt, s | imm); break;
        case 14: now(rt, s ^ imm); break;
        case 15: now(rt, imm << 16); break;
        case 16:
            if (w == 0x42000010)
                psx_rfe(c);
            else if (rs == 0)
                later(rt, psx_mfc0(c, (int)rd));
            else
                psx_mtc0(c, (int)rd, t);
            break;
        case 18:
            if (rs & 16)
                gte_cmd(c.gte, w & 0x1FFFFFF);
            else if (rs == 0)
                later(rt, gte_mfc2(c.gte, (int)rd));
            else if (rs == 2)
                later(rt, gte_cfc2(c.gte, (int)rd));
            else if (rs == 4)
                gte_mtc2(c.gte, (int)rd, t);
            else
                gte_ctc2(c.gte, (int)rd, t);
            break;
        case 32: later(rt, (u32)(s32)(s8)LB(a)); break;
        case 33: if (mem(a, 2, false); !drop) later(rt, (u32)(s32)(s16)LH(a)); break;
        case 35: if (mem(a, 4, false); !drop) later(rt, LW(a)); break;
        case 36: later(rt, LB(a)); break;
        case 37: if (mem(a, 2, false); !drop) later(rt, LH(a)); break;
        case 34: case 38: {                     // byte by byte, as the bus does it
            u32 x = load_reg == (int)rt ? load_value : t, word = LW(a & ~3u);
            u8 b[4], m[4];
            memcpy(b, &x, 4), memcpy(m, &word, 4);
            int k = (int)(a & 3);
            if (op == 34)
                for (int i = 0; i <= k; i++)
                    b[3 - i] = m[k - i];
            else
                for (int i = k; i < 4; i++)
                    b[i - k] = m[i];
            memcpy(&x, b, 4);
            later(rt, x);
            break;
        }
        case 40: mem(a, 1, true); if (!drop) SB(a, t); break;
        case 41: mem(a, 2, true); if (!drop) SH(a, t); break;
        case 43: mem(a, 4, true); if (!drop) SW(a, t); break;
        case 42: case 46: {
            mem(a & ~3u, 4, true);
            if (drop)
                break;
            u32 word = LW(a & ~3u);
            u8 b[4], m[4];
            memcpy(b, &t, 4), memcpy(m, &word, 4);
            int k = (int)(a & 3);
            if (op == 42)
                for (int i = 0; i <= k; i++)
                    m[k - i] = b[3 - i];
            else
                for (int i = k; i < 4; i++)
                    m[i] = b[i - k];
            memcpy(&word, m, 4);
            SW(a & ~3u, word);
            break;
        }
        case 50: mem(a, 4, false); if (!drop) gte_mtc2(c.gte, (int)rt, LW(a)); break;
        case 58: mem(a, 4, true); if (!drop) SW(a, gte_mfc2(c.gte, (int)rt)); break;
        default: drop = "not an instruction";
        }
        if (drop)
            return;
        if (load_reg && load_reg != out && load_reg != loaded)
            c.r[load_reg] = load_value;
        load_reg = 0;
        if (out)
            c.r[out] = v;
        if (loaded)
            load_reg = loaded, load_value = v;
    }
};

// ---- random starts -----------------------------------------------------------------
static u64 g_random;
static u32 rnd()
{
    g_random += 0x9E3779B97F4A7C15;
    u64 z = g_random;
    z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9, z = (z ^ z >> 27) * 0x94D049BB133111EB;
    return (u32)(z >> 32);
}
#if __has_include("addresses.h")
#include "addresses.h"
#else
constexpr u32 EDITION_GP = 0x80125830;      // the made up program of synth.py
#endif
constexpr u32 FREE = 0x80128000, FREE_END = 0x801E0000, STACK = 0x801F0000;

static u32 random_word()
{
    static const u32 edge[] = {0, 1, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0x8000, 0x7FFF, 0xFFFF8000, 0xFFFF, 0x80, 0xFF, 2, 4};
    u32 x = rnd() % 100;
    if (x < 25)
        return FREE + (rnd() % (FREE_END - FREE) & ~3u);
    if (x < 30)
        return 0x1F800000 + (rnd() & 0x1FC);
    if (x < 55)
        return rnd() % 16;
    if (x < 75)
        return edge[rnd() % (sizeof edge / sizeof *edge)];
    return x < 85 ? rnd() & 0xFFFF : rnd();
}

int main(int argc, char **argv)
{
    if (argc < 5)
        return fprintf(stderr, "difftest <image.bin> <runs> <shard> <shards> [seed] [function]\n"), 2;
    load(argv[1]);
    int runs = atoi(argv[2]), shard = atoi(argv[3]), shards = atoi(argv[4]);
    u64 seed = argc > 5 ? strtoull(argv[5], nullptr, 0) : 1;
    u32 only = argc > 6 ? (u32)strtoul(argv[6], nullptr, 16) : 0;
    std::vector<u8> program(g_ram, g_ram + RAM_SIZE), before(RAM_SIZE), after(RAM_SIZE);
    std::map<std::string, u64> drops;
    u64 compared = 0, failed = 0;
    int tried = 0, reached = 0;

    static Interpreter in;
    static Ctx start, out;
    static u8 scratch_before[0x400], scratch_after[0x400];
    for (int n = 0; n < g_function_count; n++) {
        u32 entry = g_functions[n].addr;
        if (n % shards != shard || (only && entry != only))
            continue;
        tried++;
        bool done = false, bad = false;
        for (int k = 0; k < runs && !bad; k++) {
            g_random = seed * 0x1000003 + entry * 0x10001ull + (u64)k * 0x7F4A7C15;
            // A third of the runs without events, a third with events that change registers: with those the game's code seldom gets far.
            g_due = k % 3 != 0, g_scramble = k % 3 == 2;
            // memory: the program as it was loaded, with everything it leaves free filled; in half of the runs its variables too
            memcpy(before.data(), program.data(), RAM_SIZE);
            u32 *w = (u32 *)before.data();
            if (k & 1)
                for (u32 a = 0x80100000; a < FREE; a += 4)
                    if (!w[slot(a)] && !g_is_fixed[slot(a)])
                        w[slot(a)] = random_word();
            for (u32 a = FREE; a < 0x80200000; a += 4)
                w[slot(a)] = random_word();
            for (u32 a = 0; a < 0x400; a += 4) {
                u32 v = random_word();
                memcpy(scratch_before + a, &v, 4);
            }
            start = {};
            for (int r = 1; r < 32; r++)
                start.r[r] = random_word();
            start.r[28] = EDITION_GP, start.r[29] = STACK, start.r[31] = END;
            start.hi = random_word(), start.lo = random_word();
            for (int r = 0; r < 32; r++)
                gte_ctc2(start.gte, r, random_word());
            for (int r = 0; r < 32; r++)
                gte_mtc2(start.gte, r, random_word());

            memcpy(g_ram, before.data(), RAM_SIZE), memcpy(g_scratch, scratch_before, 0x400);
            g_log = g_events = 0, g_polls = 0, g_interpreting = true;
            in.c = start, in.drop = nullptr, in.load_reg = 0;
            if (!in.run(entry, 300000)) {
                drops[in.drop]++;
                continue;
            }
            u32 log = g_log, events = g_events;
            memcpy(after.data(), g_ram, RAM_SIZE), memcpy(scratch_after, g_scratch, 0x400);
            done = true;
            for (u32 p : in.path)
                g_covered[p] = 1;

            memcpy(g_ram, before.data(), RAM_SIZE), memcpy(g_scratch, scratch_before, 0x400);
            g_log = g_events = 0, g_polls = 0, g_interpreting = false;
            out = start;
            char what[400] = "";
            if (setjmp(g_escape))
                snprintf(what, sizeof what, "stopped: %s", g_why);
            else
                g_functions[n].fn(out);
            compared++;
            if (!*what)
                for (int r = 0; r < 34; r++) {
                    u32 x = r < 32 ? out.r[r] : r == 32 ? out.hi : out.lo, y = r < 32 ? in.c.r[r] : r == 32 ? in.c.hi : in.c.lo;
                    if (x != y)
                        snprintf(what + strlen(what), sizeof what - strlen(what), " r%d %08X not %08X", r, x, y);
                }
            if (!*what && memcmp(&out.gte, &in.c.gte, sizeof out.gte))
                snprintf(what, sizeof what, "the GTE differs");
            if (!*what && memcmp(out.cop0, in.c.cop0, sizeof out.cop0))
                snprintf(what, sizeof what, "cop0 differs");
            if (!*what && (g_log != log || g_events != events))
                snprintf(what, sizeof what, "%u hardware accesses, not %u, or others", g_events, events);
            if (!*what && memcmp(g_scratch, scratch_after, 0x400))
                snprintf(what, sizeof what, "the scratchpad differs");
            if (!*what && memcmp(g_ram, after.data(), RAM_SIZE))
                for (u32 a = 0; a < RAM_SIZE && !*what; a++)
                    if (g_ram[a] != after[a])
                        snprintf(what, sizeof what, "memory at %08X: %02X not %02X", 0x80000000 + a, g_ram[a], after[a]);
            if (*what) {
                printf("FAIL %08X run %d: %s\n", entry, k, what);
                failed++, bad = true;
            }
        }
        reached += done;
        if (!done)
            printf("NEVER %08X\n", entry);
    }
    for (auto &d : drops)
        printf("DROP %llu %s\n", (unsigned long long)d.second, d.first.c_str());
    // the covered instructions, for the caller to put the shards together
    printf("COVER");
    for (u32 k = 0; k < RAM_SIZE / 4; k++)
        if (g_covered[k] && !(k && g_covered[k - 1])) {
            u32 e = k;
            while (e < RAM_SIZE / 4 && g_covered[e])
                e++;
            printf(" %X+%X", k * 4, e - k);
        }
    printf("\nSUM functions %d reached %d compared %llu failed %llu\n", tried, reached, (unsigned long long)compared, (unsigned long long)failed);
    return failed != 0;
}
