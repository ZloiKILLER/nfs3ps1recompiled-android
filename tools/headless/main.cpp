// The game without a window: a script of button presses goes in, pictures come out as PNG files. For checks on the PC.
//   headless <image> <script> <folder for pictures> [real] [blind]
// The script, a command a line:
//   wait N (pictures), press BUTTON [N], hold BUTTON, release, unplug and plug (the pad), quit
//   pad 1|2 (from here on the buttons and the plug are those of this one; the second is not plugged in at the start)
//   shot NAME, vram NAME, record NAME, stop, hash, blind and draw (stops and starts drawing), pick X Y (prints the triangles at a point of
//   the picture; -1 0 ends it)
//   real (goes on with the real clock; a script's times stay pictures shown), slow MS (showing a picture takes as long), away MS (the app is
//   in the background), clock (milliseconds of the day and of the processor's work, and how many pictures were never shown)
//   card SLOT FILE (a memory card in slot 1 or 2, a file in <folder>; without it there is none)
//   movies on|off (off at the start), rate 30|60|120 (pictures of a race a second), screen HERTZ (a picture at each refresh of such a screen; 0: by the rate), racing (says whether a race is driven)
//   phone HERTZ (from here on as on a phone with such a screen: the time of day, a thread that draws by the turns of pace.h, and a screen with room
//   for three pictures; the script's times are beats of 1/60 s, whether a picture comes or not), stalls N SEED (after it: the game stands still for
//   up to half a second at about every Nth beat)
//   queue on|off [N [taken]] (the drawing in a thread of its own, gpu_queue.h; with N both threads stop now and then, N being the seed; taken: the
//   thread is ended and begun again now and then, whatever the game is at), calls (how many of each kind the
//   backend had so far: triangles, rectangles, lines, fills, uploads, copies, reads, squeezes, races, pictures; and a hash of
//   all of them), look (from here on the program itself reads some of the picture now and then, in the middle of drawing: the game hardly ever does)
//   large N (1, 2, 4 or 8: from here on also draws N times as large, and `shot` shows that)
//   exact on|off (polygons without jitter, gpu_exact()), sound NAME (what is heard goes to NAME.wav from here on; `sound off` ends it)
//   split on|off (whether the ground near the camera is drawn in parts; off, what would reach behind the camera is missing)
//   detail on|off, far off|2|4 (g_look, before the race is loaded), wide W (a window 1/W times as wide as 4:3, gpu_wide(); the pictures are kept as they are drawn, narrow)
//   drawn (where the last picture had the camera and two cars: Drawn in port.h)
//   where; the game's memory, addresses and values in hex: peek ADDRESS [WORDS], poke ADDRESS WORD, keep ADDRESS WORD (writes it before every
//   picture), until ADDRESS WORD MOST (waits for the value, at most so many pictures; stops with code 3 if it does not come), ram NAME (all
//   of it to a file). An address of the form 800F8278+234 is 234 past where the word at 800F8278 points.
// The game's clock goes by the program's steps, so a run always gives the same; `real` takes the time of day. If no picture comes for ten
// seconds, the run says where the game is and stops with code 4.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "disc.h"
#include "gpu.h"
#include "gpu_queue.h"
#include "gpu_soft.h"
#include "memcard.h"
#include "pace.h"
#include "port.h"
#include "psx.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

int gpu_unseen();

namespace {
const struct { const char *name; unsigned bit; } BUTTONS[] = {
    {"select", 1}, {"start", 8}, {"up", 0x10}, {"right", 0x20}, {"down", 0x40}, {"left", 0x80}, {"l2", 0x100}, {"r2", 0x200}, {"l1", 0x400},
    {"r1", 0x800}, {"triangle", 0x1000}, {"circle", 0x2000}, {"cross", 0x4000}, {"square", 0x8000},
};
std::vector<std::string> g_script;
size_t g_line;
int g_wait;
std::atomic<int> g_frame;
uint32_t g_until, g_until_value;                // an address, 0: none
std::vector<std::pair<uint32_t, uint32_t>> g_keep;
std::vector<int> g_steps;                       // `steps`
std::string g_steps_name;
int g_pad;                                      // the one the buttons go to, 0 or 1
unsigned g_pressed[2], g_held[2];
bool g_unplugged[2] = {false, true};
int g_slow;                                     // milliseconds that showing a picture takes
bool g_release_after;
std::string g_folder;
FILE *g_record, *g_sound;

struct Gpu : SoftGpu {
    bool blind = false;                         // draws nothing: to see what the game itself takes
    int pick_x = -1, pick_y = 0;                // a point of the picture whose triangles are printed as they are drawn
    void triangle(const GpuStyle &s, const GpuVertex v[3]) override
    {
        if (!blind && width != 1) {
            GpuStyle style = s;
            style.clip_x0 = (int16_t)squeezed(s.clip_x0), style.clip_x1 = (int16_t)squeezed(s.clip_x1);
            GpuVertex to[3] = {v[0], v[1], v[2]};
            for (GpuVertex &t : to)
                t.x = (int16_t)squeezed(t.x);
            SoftGpu::triangle(style, to);
        } else if (!blind) {
            SoftGpu::triangle(s, v);
        }
        if (pick_x < 0)
            return;
        int x = s.clip_x0 + pick_x, y = s.clip_y0 + pick_y, left = 0, right = 0;
        for (int i = 0; i < 3; i++) {
            const GpuVertex &a = v[i], &b = v[(i + 1) % 3];
            int side = (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
            left += side <= 0;
            right += side >= 0;
        }
        if (left < 3 && right < 3)
            return;
        printf("  page %d,%d depth %d clut %d,%d textured %d raw %d semi %d", s.page_x, s.page_y, s.depth, s.clut_x, s.clut_y, s.textured, s.raw_texture, s.semi);
        for (int i = 0; i < 3; i++)
            printf(" (%d,%d uv %d,%d %02X%02X%02X)", v[i].x - s.clip_x0, v[i].y - s.clip_y0, v[i].u, v[i].v, v[i].r, v[i].g, v[i].b);
        if (v[0].exact.z > 0)
            for (int i = 0; i < 3; i++)
                printf(" (%.2f,%.2f depth %.0f)", v[i].exact.x - s.clip_x0, v[i].exact.y - s.clip_y0, v[i].exact.z);
        printf("\n");
    }
    float width = 1, still = 0;
    void squeeze(float w, float at) override { width = w, still = at; }
    int squeezed(int x) const { return (int)lroundf(still + ((float)x - still) * width); }
    // roughly what the phone does, column by column: to see where things come to
    void rect(const GpuStyle &s, const GpuVertex &corner, int w, int h) override
    {
        if (blind)
            return;
        if (width == 1)
            return SoftGpu::rect(s, corner, w, h);
        GpuStyle style = s;
        style.clip_x0 = (int16_t)squeezed(s.clip_x0), style.clip_x1 = (int16_t)squeezed(s.clip_x1);
        for (int x = squeezed(corner.x); x < squeezed(corner.x + w); x++) {
            GpuVertex column = corner;
            column.x = (int16_t)x;
            column.u = (uint8_t)(corner.u + (int)(((float)x + 0.5f - still) / width + still - (float)corner.x));
            SoftGpu::rect(style, column, 1, h);
        }
    }
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override
    {
        GpuStyle style = s;
        GpuVertex from = a, to = b;
        if (width != 1) {
            style.clip_x0 = (int16_t)squeezed(s.clip_x0), style.clip_x1 = (int16_t)squeezed(s.clip_x1);
            from.x = (int16_t)squeezed(a.x), to.x = (int16_t)squeezed(b.x);
        }
        if (!blind)
            SoftGpu::line(style, from, to);
    }
} g_gpu;

int g_stops;                                    // the seed of the two threads' stops, 0: none
bool g_look_back;                               // see `look`
bool g_taken;                                   // the thread is ended and begun again now and then
bool perhaps(unsigned of)
{
    static std::atomic<unsigned> seed;
    thread_local std::minstd_rand chance((unsigned)g_stops * 16 + ++seed);
    return chance() / 7 % of == 0;
}
void stop_somewhere()
{
    if (g_stops && perhaps(4))
        std::this_thread::sleep_for(std::chrono::microseconds(500 * (1 + perhaps(2) + 4 * perhaps(4))));
}

// All that the backend is told, one after another: the same whatever thread it comes from
struct Heard : GpuBackend {
    uint32_t hash = 2166136261u, seen = 0;      // seen: what came back to the game's side
    long calls[11] = {};                        // by the numbers below
    void add(const void *data, size_t size)
    {
        for (size_t i = 0; i < size; i++)
            hash = (hash ^ ((const unsigned char *)data)[i]) * 16777619u;
    }
    void call(std::initializer_list<int> what) { calls[*what.begin()]++, add(what.begin(), what.size() * sizeof(int)); }
    // what lies between the fields is nobody's
    void add(const GpuStyle &s) { add(&s, offsetof(GpuStyle, haze) + sizeof s.haze); }
    void add(const GpuVertex &v) { add(&v, offsetof(GpuVertex, v) + 1), add(&v.exact, sizeof v.exact), add(&v.haze, 1); }

    void triangle(const GpuStyle &s, const GpuVertex v[3]) override { call({1}), add(s), add(v[0]), add(v[1]), add(v[2]), g_gpu.triangle(s, v); }
    void rect(const GpuStyle &s, const GpuVertex &c, int w, int h) override { call({2, w, h}), add(s), add(c), g_gpu.rect(s, c, w, h); }
    void line(const GpuStyle &s, const GpuVertex &a, const GpuVertex &b) override { call({3}), add(s), add(a), add(b), g_gpu.line(s, a, b); }
    void fill(int x, int y, int w, int h, uint16_t c) override { call({4, x, y, w, h, c}), g_gpu.fill(x, y, w, h, c); }
    void upload(int x, int y, int w, int h, const uint16_t *p) override { call({5, x, y, w, h}), add(p, (size_t)w * h * 2), g_gpu.upload(x, y, w, h, p); }
    void copy(int fx, int fy, int x, int y, int w, int h) override { call({6, fx, fy, x, y, w, h}), g_gpu.copy(fx, fy, x, y, w, h); }
    void read(int x, int y, int w, int h, uint16_t *p) override { stop_somewhere(), call({7, x, y, w, h}), g_gpu.read(x, y, w, h, p), add(p, (size_t)w * h * 2); }
    void squeeze(float w, float at) override { call({8}), add(&w, 4), add(&at, 4), g_gpu.squeeze(w, at); }
    void race() override { call({9}), g_gpu.race(); }
    void present(const GpuDisplay &d) override { call({10, d.x, d.y, d.w, d.h, d.rgb24, d.enabled}), add(&d.wide, 4), g_gpu.present(d); }
} g_heard;
GpuQueue g_queue(g_heard);
bool g_from_refresh;
FILE *g_trace;                                  // `trace`
long g_moves[3];                                // `moves`
int g_pairs, g_pairs_clear = -1;                // `pairs`
std::string g_pairs_name;
long g_pair_step = -1;
void refresh_alone(double time)
{
    if (g_pairs > 0)
        g_queue.compare([](const GpuDisplay &d, const Scene &s, bool moved) {
            if (moved ? s.step == g_pair_step : false)
                return;
            g_gpu.write_png((g_folder + "/" + g_pairs_name + std::to_string(s.step) + (moved ? "m" : "o") + ".png").c_str(), d);
            if (!moved)
                g_pairs -= g_pair_step != s.step, g_pair_step = (long)s.step;
        }, g_pairs_clear);
    if (!g_queue.refresh(time))
        return;
    g_moves[0]++, g_moves[1] += g_queue.shown().between, g_moves[2] += g_queue.shown().short_of > 0;
    if (g_trace) {
        const Between::Shown &s = g_queue.shown();
        fprintf(g_trace, "%.6f %.4f %.3f", time, g_queue.between().now(), g_queue.between().behind());
        for (int v = 0; v < 2; v++)
            for (const ScenePlace *p : {&s.view[v].at, &s.car[v][0], &s.car[v][1]})
                for (double d : {p->place[0], p->place[1], p->place[2], p->turn[6], p->turn[7], p->turn[8]})
                    fprintf(g_trace, " %.5f", d);
        fprintf(g_trace, "\n");
    }
    g_from_refresh = true;
    host_frame();
    g_from_refresh = false;
}
void refresh_apart(double)                      // the thread shows what it can in the meantime
{
    g_from_refresh = true;
    host_frame();
    g_from_refresh = false;
}
void show_slowly()
{
    for (auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(g_slow); std::chrono::steady_clock::now() < end;) {}
}
// begins or ends the thread that draws
std::atomic<double> g_seconds{0};               // the time of the game, for the other thread
std::atomic<long> g_drawn_again{0};
void queue(bool on)
{
    g_queue.stop();
    if (on && !g_queue.start({[] { return true; }, [](const GpuQueue::Picture &) { show_slowly(), stop_somewhere(), g_drawn_again++; }, [] {},
                             [] { std::this_thread::sleep_for(std::chrono::microseconds(500)), stop_somewhere(); return GpuQueue::When{g_seconds, g_seconds}; }}))
        host_stop("no thread for the drawing");
}

// The phone as android_main.cpp has it: the race goes by the time of day, a thread draws by the turns of pace.h, and nothing but the screen's beat
// tells the script that time goes on. The screen has a refresh every g_refresh_ns and three places for what waits for it.
bool g_phone;
unsigned g_stalls;                              // `stalls`
double g_refresh_ns;
Rhythm g_rhythm;
Keeping g_keeping_up;
int64_t g_wanted, g_shown_at, g_begun;
std::atomic<long> g_turns_taken;
std::vector<std::pair<int64_t, int64_t>> g_told;    // shown at, asked for: heard of two refreshes later
int64_t ns_now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void sleep_till(int64_t at)
{
    while (ns_now() < at - 2000000)
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    while (ns_now() < at)
        std::this_thread::yield();
}
GpuQueue::When phone_turn()
{
    g_turns_taken++;
    const int64_t now = ns_now();
    while (!g_told.empty() && g_told[0].first + 2 * g_refresh_ns < (double)now)
        g_rhythm.shown(g_told[0].first, g_told[0].second), g_told.erase(g_told.begin());
    const Rhythm::Turn turn = g_rhythm.next(now, g_keeping_up.every());
    const unsigned every = g_keeping_up.every();
    g_keeping_up.picture(turn.went, 1e9 / g_refresh_ns);
    if (every != g_keeping_up.every())
        printf("[%d] a picture at every %u. refresh\n", (int)g_frame, g_keeping_up.every());
    g_wanted = turn.wanted;
    sleep_till(turn.start);
    g_begun = ns_now();
    return {turn.time / 1e9, g_begun / 1e9};
}
void phone_show(const GpuQueue::Picture &p)
{
    show_slowly();
    g_drawn_again++;
    const int64_t from = ns_now(), R = (int64_t)g_refresh_ns;
    int64_t at = ((std::max)(from, p.kept ? g_wanted : 0) / R + 1) * R;
    at = (std::max)(at, g_shown_at + R);
    sleep_till(at - 3 * R);
    g_shown_at = at;
    if (!p.kept)
        return;
    g_rhythm.handed((double)(ns_now() - from));
    g_told.push_back({at, g_wanted});
    if (g_trace) {
        const Between::Shown &s = g_queue.shown();
        fprintf(g_trace, "%.6f %.4f %.3f", at / 1e9, g_queue.between().now(), g_queue.between().behind());
        for (int v = 0; v < 2; v++)
            for (const ScenePlace *q : {&s.view[v].at, &s.car[v][0], &s.car[v][1]})
                for (double d : {q->place[0], q->place[1], q->place[2], q->turn[6], q->turn[7], q->turn[8]})
                    fprintf(g_trace, " %.5f", d);
        fprintf(g_trace, " %.2f %.2f %.2f %.2f %d %d %.3f\n", p.drawn_ms, p.idle_ms, p.game_ms, (from - g_begun) / 1e6, p.first, s.short_of, (at - g_wanted) / g_refresh_ns);
    }
}
void phone(double hertz)
{
    g_phone = true, g_refresh_ns = 1e9 / hertz, g_rhythm.refresh(g_refresh_ns);
    timeBeginPeriod(1);                         // or a sleep of 1 ms takes up to 15
    port_real_clock();
    g_queue.start({[] { return true; }, phone_show, [] {}, phone_turn});
    g_fast = &g_queue, gpu_fast(true);
}

// A recording for tests/gpu_compare.cpp: the GPU's state and memory, then all it is told
// piece by piece: how many words, the words, how many exact points, and for each its word's number and an Exact
void record_words(const uint32_t *words, int count, const Exact *exact)
{
    fwrite(&count, 4, 1, g_record);
    fwrite(words, 4, count, g_record);
    int known = 0;
    for (int i = 0; exact && i < count; i++)
        known += exact[i].z > 0;
    fwrite(&known, 4, 1, g_record);
    for (int i = 0; known && i < count; i++)
        if (exact[i].z > 0) {
            fwrite(&i, 4, 1, g_record);
            fwrite(&exact[i], 16, 1, g_record);     // without the owner
        }
}
void record(const std::string &path)
{
    g_record = fopen(path.c_str(), "wb");
    if (!g_record)
        host_stop("the recording cannot be written");
    unsigned char state[96];
    gpu_save_state(state);
    fwrite("GPUY", 1, 4, g_record);
    fwrite(state, 1, 96, g_record);
    fwrite(g_gpu.vram, 1, sizeof g_gpu.vram, g_record);
    const int shown[4] = {g_gpu.display.x, g_gpu.display.y, g_gpu.display.w, g_gpu.display.h};
    fwrite(shown, sizeof shown, 1, g_record);
    gpu_listener = record_words;
}

uint32_t hash_of(const void *data, size_t size)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; i++)
        h = (h ^ ((const unsigned char *)data)[i]) * 16777619u;
    return h;
}
// Which of the game's functions are at work, the innermost first
void where()
{
    static bool ready = SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    void *at[62];
    int n = ready ? CaptureStackBackTrace(0, 62, at, nullptr) : 0;
    printf("[%d] where:", (int)g_frame);
    for (int i = 0; i < n; i++) {
        alignas(SYMBOL_INFO) char room[sizeof(SYMBOL_INFO) + 256] = {};
        SYMBOL_INFO *s = (SYMBOL_INFO *)room;
        s->SizeOfStruct = sizeof *s;
        s->MaxNameLen = 255;
        if (SymFromAddr(GetCurrentProcess(), (DWORD64)at[i], nullptr, s) && s->Name[1] == '_' && strchr("FNT", s->Name[0]))
            printf(" %s", s->Name);
    }
    printf("\n");
}
[[noreturn]] void quit(int code);
// No picture for ten seconds: the game hangs. Says where, seen from a thread of its own.
void watch(HANDLE game)
{
    for (int last = -1, still = 0; still < 10; std::this_thread::sleep_for(std::chrono::seconds(1))) {
        still = g_frame == last ? still + 1 : 0;
        last = g_frame;
    }
    printf("[%d] hangs\n", (int)g_frame);
    HANDLE process = GetCurrentProcess();
    SymInitialize(process, nullptr, TRUE);
    for (int look = 0; look < 3; look++) {
        SuspendThread(game);
        alignas(16) CONTEXT c = {};
        c.ContextFlags = CONTEXT_FULL;
        GetThreadContext(game, &c);
        STACKFRAME64 f = {};
        f.AddrPC = {c.Rip, 0, AddrModeFlat}, f.AddrFrame = {c.Rbp, 0, AddrModeFlat}, f.AddrStack = {c.Rsp, 0, AddrModeFlat};
        for (int i = 0; i < 40 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, game, &f, &c, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr); i++) {
            alignas(SYMBOL_INFO) char room[sizeof(SYMBOL_INFO) + 256] = {};
            SYMBOL_INFO *s = (SYMBOL_INFO *)room;
            s->SizeOfStruct = sizeof *s;
            s->MaxNameLen = 255;
            DWORD64 past = 0;
            if (SymFromAddr(process, f.AddrPC.Offset, &past, s))
                printf(" %s+%llX", s->Name, (unsigned long long)past);
        }
        printf("\n");
        ResumeThread(game);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    quit(4);
}
void write_ram(const std::string &name)
{
    if (FILE *f = fopen((g_folder + "/" + name + ".ram").c_str(), "wb"))
        fwrite(g_ram, 1, RAM_SIZE, f), fclose(f);
}
void step_done(int beat)
{
    for (int s : g_steps)
        if (s == beat)
            write_ram(g_steps_name + std::to_string(beat));
}
void sound_file(const std::string &path);
[[noreturn]] void quit(int code)
{
    sound_file("");
    fflush(nullptr);
    _Exit(code);
}
void sound_file(const std::string &path)       // "": ends it
{
    if (g_sound) {
        uint32_t size = (uint32_t)ftell(g_sound) - 44;
        const uint32_t head[11] = {0x46464952, 36 + size, 0x45564157, 0x20746D66, 16, 0x00020001, 44100, 44100 * 4, 0x00100004, 0x61746164, size};
        fseek(g_sound, 0, SEEK_SET);
        fwrite(head, 4, 11, g_sound);
        fclose(g_sound);
    }
    g_sound = path.empty() ? nullptr : fopen(path.c_str(), "wb");
    if (g_sound)
        fseek(g_sound, 44, SEEK_SET);
}
}

void host_sound(const int16_t *samples, int count)
{
    if (g_sound)
        fwrite(samples, 4, count, g_sound);
}
void host_log(const char *line) { printf("[%d] %s\n", (int)g_frame, line); }
void host_stop(const char *why)
{
    printf("[%d] %s\n", (int)g_frame, why);
    where();
    write_ram("stopped");
    quit(1);
}
void go_on();
void host_pad(int port, HostPad &pad)
{
    if (g_phone && port == 0) {
        if (g_stalls && perhaps(g_stalls))
            std::this_thread::sleep_for(std::chrono::milliseconds(60 + 60 * (rand() % 8)));
        static long pictures;
        static int none;
        none = pictures == g_drawn_again ? none + 1 : 0, pictures = g_drawn_again;
        if (none > 600) {                       // the beats go on, but nothing is shown: ten seconds
            printf("[%d] shows nothing\n", (int)g_frame);
            where();
            if (none == 604)
                write_ram("stopped"), quit(4);
        }
        go_on();
    }
    g_seconds = port_seconds();
    if (g_taken && perhaps(6))
        queue(true);
    static int asked;
    if (g_look_back && ++asked % 16 == 0) {
        static uint16_t pixels[1024 * 32];
        gpu_backend()->read(0, asked % 480, 1024, 32, pixels);
        g_heard.seen = hash_of(pixels, sizeof pixels) + g_heard.seen * 31;
    }
    pad = {!g_unplugged[port], (uint16_t)g_pressed[port], 0x80, 0x80, 0x80, 0x80};
}

void host_frame()
{
    if (!g_from_refresh && (g_queue.running() || g_fast))
        g_queue.picture({}), stop_somewhere();
    else
        show_slowly();
    if (!g_phone)
        go_on();
}
void go_on()
{
    g_frame++;
    for (auto &k : g_keep)
        SW(k.first, k.second);
    if (g_until && LW(g_until) == g_until_value)
        g_until = 0, g_wait = 0;
    if (g_until && g_wait == 1) {
        printf("[%d] %08X is %08X, not %08X\n", (int)g_frame, g_until, LW(g_until), g_until_value);
        where();
        quit(3);
    }
    if (g_wait > 0 && --g_wait > 0)
        return;
    if (g_release_after) {                      // a press ends, and the game gets some time to see that
        g_release_after = false;
        g_pressed[g_pad] = g_held[g_pad];
        g_wait = 8;
        return;
    }
    if (!g_phone)
        g_queue.finish();                       // the script may ask for what is drawn
    while (g_line < g_script.size()) {
        std::istringstream in(g_script[g_line++]);
        std::string what, name;
        in >> what;
        if (what.empty() || what[0] == '#')
            continue;
        if (what == "wait") {
            in >> g_wait;
            return;
        }
        if (what == "press" || what == "hold") {
            in >> name;
            unsigned bit = 0;
            for (auto &b : BUTTONS)
                bit = name == b.name ? b.bit : bit;
            if (!bit)
                host_stop(("no button " + name).c_str());
            if (what == "hold") {               // together with those already held
                g_pressed[g_pad] = g_held[g_pad] |= bit;
                continue;
            }
            g_pressed[g_pad] = g_held[g_pad] | bit;
            g_release_after = true;
            if (!(in >> g_wait))
                g_wait = 6;
            return;
        }
        if (what == "drawn") {
            printf("[%d] drawn %d", (int)g_frame, g_drawn.evenly);
            for (const auto *of : {g_drawn.camera, g_drawn.car[0], g_drawn.car[1]})
                for (int i = 0; i < 12; i++)
                    printf(" %d", of[i]);
            printf("\n");
            continue;
        }
        if (what == "peek" || what == "poke" || what == "keep" || what == "until") {
            uint32_t at = 0, value = 1;
            std::string address;
            in >> address >> std::hex >> value >> std::dec;
            size_t plus = address.find('+');
            at = (uint32_t)std::stoul(address, nullptr, 16);
            if (plus != std::string::npos)
                at = LW(at) + (uint32_t)std::stoul(address.substr(plus + 1), nullptr, 16);
            if (what == "peek") {
                printf("[%d] %08X:", (int)g_frame, at);
                for (uint32_t i = 0; i < value; i++)
                    printf(" %08X", LW(at + 4 * i));
                printf("\n");
                continue;
            }
            if (what == "until") {
                in >> g_wait;
                g_until = at;
                g_until_value = value;
                return;
            }
            SW(at, value);
            if (what == "keep")
                g_keep.push_back({at, value});
            continue;
        }
        in >> name;
        if (what == "ram") {
            write_ram(name);
        } else if (what == "steps") {           // NAME BEAT BEAT ...: the RAM as it is after those steps of a race, in NAMEbeat.ram
            g_steps_name = name, g_steps.clear(), g_step_done = step_done;
            for (int beat; in >> beat;)
                g_steps.push_back(beat);
        } else if (what == "release")
            g_pressed[g_pad] = g_held[g_pad] = 0;
        else if (what == "unplug" || what == "plug")
            g_unplugged[g_pad] = what == "unplug";
        else if (what == "pad")
            g_pad = std::stoi(name) == 2;
        else if (what == "pick") {              // X Y; X -1 ends it
            g_gpu.pick_x = std::stoi(name);
            in >> g_gpu.pick_y;
        } else if (what == "blind" || what == "draw")
            g_gpu.blind = what == "blind";
        else if (what == "shot") {
            g_gpu.write_png((g_folder + "/" + name + ".png").c_str(), g_gpu.display);
            if (g_gpu.display.wide != 1)
                printf("[%d] %s is %.2f wide\n", (int)g_frame, name.c_str(), g_gpu.display.wide);
            if (g_gpu.display.photo)
                printf("[%d] %s is a photo\n", (int)g_frame, name.c_str());
        }
        else if (what == "vram")
            g_gpu.write_vram_png((g_folder + "/" + name + ".png").c_str());
        else if (what == "sound")
            sound_file(name == "off" ? "" : g_folder + "/" + name + ".wav");
        else if (what == "detail")
            g_look.detail = name == "on";
        else if (what == "lists")               // read straight from the memory, word by word, or both, compared
            printf("[%d] lists %d\n", (int)g_frame, gpu_lists_check(name == "both")), g_gpu_by_words = name == "words";
        else if (what == "road")                // ours, the game's or both, compared
            printf("[%d] road %d\n", (int)g_frame, near_road_check(name == "both")), g_near_road = name != "game";
        else if (what == "split")
            g_tune.split_ground = name == "on" ? 0x190 : 0;
        else if (what == "far")
            g_look.reach = name == "off" ? 1 : (std::max)(atoi(name.c_str()), 2);
        else if (what == "wide" && (g_look.wide = std::stof(name) < 1, true))
            gpu_wide((float)atof(name.c_str()));
        else if (what == "card") {              // SLOT FILE: a memory card, 1 or 2
            std::string file;
            in >> file;
            card_insert(std::stoi(name) - 1, g_folder + "/" + file);
        } else if (what == "queue") {
            std::string taken;
            g_stops = 0;
            in >> g_stops >> taken;
            g_taken = !taken.empty();
            queue(name == "on");
        } else if (what == "look")
            g_look_back = true;
        else if (what == "calls") {
            printf("[%d] calls", (int)g_frame);
            for (int kind = 1; kind <= 10; kind++)
                printf(" %ld", g_heard.calls[kind]);
            printf(" %08X %08X\n", g_heard.hash, g_heard.seen);
        } else if (what == "rate")
            g_picture_halves = 120 / (unsigned)std::stoi(name);
        else if (what == "screen")              // HERTZ: a picture at each refresh of such a screen; 0: by the rate
            g_refresh_beats = std::stod(name) > 0 ? 60 / std::stod(name) : 0;
        else if (what == "fast") {              // HERTZ: the race's pictures shown several times, on such a screen, as redraw.h has it; 0: ends it. After `queue on` by the thread
            const double hertz = std::stod(name);
            const bool alone = !g_queue.running();      // else the thread shows them as often as it can
            g_refresh_beats = hertz > 0 ? 60 / hertz : 0;
            g_refresh_alone = alone ? refresh_alone : refresh_apart;
            g_queue.alone(hertz > 0 && alone), g_fast = hertz > 0 ? &g_queue : nullptr, gpu_fast(hertz > 0);
        } else if (what == "phone") {           // HERTZ: from here on all is as on a phone with such a screen; a script's times are beats of the screen of 60 Hz
            phone(std::stod(name));
        } else if (what == "stalls") {          // N SEED: after `phone`, the game stands still for up to half a second at about every Nth beat; 0: no more
            in >> g_stops, g_stalls = (unsigned)std::stoi(name), srand((unsigned)g_stops);
        } else if (what == "pairs")             // NAME N [CLEAR]: of the next N pictures of `fast` the one before moved to the same moment, and the picture itself; CLEAR: GpuQueue::compare()
            g_pairs_name = name, in >> g_pairs, in >> std::hex >> g_pairs_clear || (g_pairs_clear = -1);
        else if (what == "trace") {             // NAME: at each refresh the time, the moment and how far behind it is, then for each view the camera and two cars: place and direction. off: ends it
            if (g_phone)
                g_queue.finish();
            if (g_trace)
                fclose(g_trace);
            g_trace = name == "off" ? nullptr : fopen((g_folder + "/" + name + ".txt").c_str(), "w");
            if (g_phone)
                g_queue.go_on();
        } else if (what == "moves")               // of the refreshes since the last call: all, those between two pictures of the game, those not moved all the way; with `phone` the turns the thread took for a race; pictures drawn by the thread
            printf("[%d] moves %ld %ld %ld %ld %ld\n", (int)g_frame, g_moves[0], g_moves[1], g_moves[2], g_turns_taken.exchange(0), g_drawn_again.exchange(0)), g_moves[0] = g_moves[1] = g_moves[2] = 0;
        else if (what == "racing")
            printf("[%d] racing %d\n", (int)g_frame, port_racing());
        else if (what == "movies")
            g_movies = name == "on";
        else if (what == "large")
            g_gpu.enlarge(std::stoi(name));
        else if (what == "exact")
            gpu_exact(name == "on");
        else if (what == "both")
            g_look.both = name == "on";
        else if (what == "extras") {            // letters: h the haze, l soft shadows and lights, s sharp instruments, t textures with holes, m smooth menus
            const auto has = [&](char letter) { return name.find(letter) != std::string::npos; };
            gpu_extras({has('h'), has('l'), has('s'), has('t'), has('m')});
        }
        else if (what == "record")
            record(g_folder + "/" + name + ".gpu");
        else if (what == "real")
            port_real_clock();
        else if (what == "slow")
            g_slow = std::stoi(name);
        else if (what == "away") {
            port_pause();
            std::this_thread::sleep_for(std::chrono::milliseconds(std::stoi(name)));
            port_resume();
        } else if (what == "clock") {
            FILETIME t[4];
            GetProcessTimes(GetCurrentProcess(), t, t + 1, t + 2, t + 3);
            auto ms = [](FILETIME f) { return ((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10000; };
            printf("[%d] clock %llu work %llu unseen %d\n", (int)g_frame, (unsigned long long)GetTickCount64(),
                   (unsigned long long)(ms(t[2]) + ms(t[3])), gpu_unseen());
            fflush(stdout);
        } else if (what == "stop")
            gpu_listener = nullptr, fclose(g_record);
        else if (what == "hash")
            printf("[%d] hash %08X %08X\n", (int)g_frame, hash_of(g_ram, RAM_SIZE), hash_of(g_gpu.vram, sizeof g_gpu.vram));
        else if (what == "where")
            where();
        else if (what == "quit")
            quit(0);
        else
            host_stop(("no command " + what).c_str());
    }
    quit(0);
}

int main(int count, char **args)
{
    if (count < 4)
        return printf("headless <image> <script> <folder> [real]\n"), 2;
    std::ifstream script(args[2]);
    for (std::string line; std::getline(script, line);)
        g_script.push_back(line);
    g_folder = args[3];
    std::string error;
    Disc *disc = disc_open(args[1], error);
    if (!disc)
        return printf("%s\n", error.c_str()), 2;
    gpu_init(&g_queue);
    g_movies = false;
    bool real = false;
    for (int i = 4; i < count; i++) {
        real = real || !strcmp(args[i], "real");
        g_gpu.blind = g_gpu.blind || !strcmp(args[i], "blind");
    }
    if (!real)
        port_fixed_clock();
    HANDLE game;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &game, 0, FALSE, DUPLICATE_SAME_ACCESS);
    std::thread(watch, game).detach();
    port_run(disc);
}
