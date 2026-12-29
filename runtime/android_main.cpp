// The Android side of the port: the window, the disc image, the pads, the log. The buttons drawn on the screen are Java
// (android/.../TouchPadView.java) and arrive here through JNI.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "disc.h"
#include "fps.h"
#include "events.h"
#include "gpu.h"
#include "gpu_gles.h"
#include "gpu_queue.h"
#include "journal.h"
#include "memcard.h"
#include "pace.h"
#include "port.h"
#include "sound_queue.h"
#include "texts.h"

namespace {

const char *const TITLE = "NFS III PS1";

std::atomic<uint32_t> g_touch{0};       // the buttons held on the screen, from Java's UI thread

SDL_Window *g_window = nullptr;
SDL_AudioStream *g_sound = nullptr;     // what waits for the phone's sound; no sound without it
SDL_Gamepad *g_pads[2] = {};            // by port
std::string g_chosen[2];                // the pad the player has given to the port, by Android's descriptor of it; "" is any
bool g_suspended = false;               // VRAM is put away, the game's clock stands
bool g_context_lost = false;
bool g_no_graphics = false;             // the new context cannot draw, or there is none
bool g_ending = false;                  // the activity has been told so, and only its end is waited for
bool g_redraw = false;                  // the window has lost its picture; while the game stands nothing else brings it back
GpuQueue *g_queue = nullptr;            // draws on a second core (gpu_queue.h), for more than 30 pictures a second
bool g_second_core = false;             // and it can be done
SDL_GLContext g_context = nullptr;      // while that thread has it
int g_gone = 0;                         // calls of host_pad that still report the first player's pad as unplugged
std::atomic<bool> g_paused{false};      // the pause's window is open, from Java's UI thread
int g_back = 0;                         // calls of host_pad that still report Back
std::atomic<bool> g_device_gone{false}; // Android has lost an input device, from Java's UI thread

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void say(const char *format, ...)
{
    char line[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    host_log(line);
}

// For the debug mode: how long the graphics chip has to do with a race's pictures, as Android tells it. Nothing is asked of the chip itself.
class ChipTimes {
public:
    // handed: when the picture was about to be handed over, done: when the chip was ready with it; the pictures in their order
    void picture(int64_t handed, int64_t done)
    {
        if (done <= 0 || handed - handed_ > 100000000 || handed <= handed_) {   // not told, or there were others in between
            done_ = done > 0 ? done : 0, handed_ = handed;
            return;
        }
        if (done_ > 0) {
            const double after = (double)(done - handed) / 1e6, own = (double)(done - std::max(done_, handed)) / 1e6;
            after_ += after, own_ += own, most_ = std::max(most_, after), behind_ += done_ > handed;
            if (++count_ == 1000) {
                say("the chip: ready %.2f ms after a picture is handed over, the longest %.1f; %.2f of them for this one alone; at %d of %d it still had the one before to do",
                    after_ / count_, most_, own_ / count_, behind_, count_);
                after_ = own_ = most_ = 0, behind_ = count_ = 0;
            }
        }
        done_ = done, handed_ = handed;
    }

private:
    int64_t done_ = 0, handed_ = 0;
    double after_ = 0, own_ = 0, most_ = 0;
    int behind_ = 0, count_ = 0;
};

// Asks Android for the refresh of the screen that a picture is to come at (pace.h), and hears from it when the earlier ones did. On the thread
// that draws.
class Shows {
public:
    // Before pictures go to a new surface, on the game's thread: SDL is asked about the window and the screen.
    void ready()
    {
        const EGLDisplay display = eglGetCurrentDisplay();
        const EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
        if (surface != surface_)
            begin(display, surface);
    }
    // moment: the picture's port_moment()
    void ask(double moment, bool racing)
    {
        forget(before_), forget(last_);
        remind(racing);
        if (!able_) {
            if (++count_ % 64 == 0)
                fit(refresh_now());
            return;
        }
        const EGLDisplay display = eglGetCurrentDisplay();
        const EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
        answers(display, surface);
        const int64_t wanted = pacer_.next(ns_now(), moment - moment_);
        moment_ = moment;
        const u64 length = (u64)std::llround(pacer_.beat());
        if (count_ % 32 == 0 && length && length != length_)
            ev_set_beat(length_ = length);
        put(display, surface, wanted, ns_now(), false);
    }
    // For a picture of a race that is drawn anew for each refresh (redraw.h): waits until the screen has room for one, and gives the time in
    // seconds that it will be seen at, and that it is now. again(): it has been drawn.
    GpuQueue::When turn()
    {
        remind(true);
        if (able_)
            answers(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW));
        else if (++count_ % 64 == 0)
            fit(refresh_now());
        const Rhythm::Turn turn = rhythm_.next(ns_now(), base_ * keeping_.every());
        const unsigned every = keeping_.every();
        keeping_.picture(turn.went, hertz_ / base_);
        if (every != keeping_.every())
            say("%.0f pictures a second", hertz_ / base_ / keeping_.every());
        wanted_at_ = turn.wanted;
        if (held_ && done(std::max<int64_t>(turn.start - ns_now(), 0))) {
            const double before = swaps.all;
            hand_over(false);
            swaps.resting += swaps.all - before;
        }
        std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(turn.start))));
        return {turn.time / 1e9, (double)ns_now() / 1e9};
    }
    // Android has whoever hands over a picture wait till the chip is done with the one before (BufferQueueProducer::queueBuffer, "Throttling EGL
    // Production"). In a race the chip mostly still has that one to do, and the thread would stand still for 1 to 3 ms of its 8. So the chip gets the
    // picture to work on, but the screen is only told of it when that one before is done, and the thread draws the next one meanwhile. The picture
    // is seen no later for that: the chip cannot have done it earlier. At the latest it is told before the chip gets draws of the next one.
    // waited: ms that the drawing had to wait for room in the window.
    void again(double waited)
    {
        rhythm_.waited(waited * 1e6);
        hand_over_now(false);
        const int64_t from = ns_now();
        const double worked = journal_debug() ? gpu_gles_thread_ms() : 0;
        forget(before_);
        before_ = last_, last_ = make_sync_ ? make_sync_(eglGetCurrentDisplay(), EGL_SYNC_FENCE_KHR, nullptr) : EGL_NO_SYNC_KHR;
        held_ = true, held_wanted_ = wanted_at_, held_drawn_ = ns_now();
        if (done(0))
            return hand_over(false);
        glFlush();
        looked_ = ns_now();
        swaps.put_off++;
        swaps.all += (double)(looked_ - from) / 1e6, swaps.worked += journal_debug() ? gpu_gles_thread_ms() - worked : 0;
    }
    // Now and then while the next one is drawn
    void meanwhile()
    {
        if (!held_)
            return;
        const int64_t now = ns_now();
        if (now - looked_ < BETWEEN_LOOKS)
            return;
        looked_ = now;
        if (done(0))
            hand_over(true);
    }
    // drawing: it is in the time for drawing the next one
    void hand_over_now(bool drawing)
    {
        if (!held_)
            return;
        swaps.at_last += drawing;
        hand_over(drawing);
    }
    // ns: how long the swap of any other picture took
    void handed(double ns)
    {
        if (able_)
            pacer_.handed(ns);
    }
    void restart() { surface_ = EGL_NO_SURFACE; }

    // For the log, since somebody read it and cleared it
    struct Swaps {
        double all = 0, worked = 0;                     // ms, with what it takes to give the chip one that is put off; and how much of that the thread was on a core
        double drawing = 0, drawing_worked = 0;         // of these, what was in the time for drawing the next picture
        double resting = 0;                             // and what was in the time that turn() took
        double later = 0;                               // ms from the end of the drawing to that, of those that were put off
        int put_off = 0, at_last = 0;                   // so many were, and so many of them to the last moment
    } swaps;
    double ahead() const { return rhythm_.ahead(); }

    double hertz() const { return hertz_; }     // of the screen, as far as it is known

    // What the player has chosen: 30, 60, 120 or, for as many as the screen shows, 0; and whether there is anything to draw between two steps
    int chosen = 60;
    bool between = false;
    bool anew = false;                          // a race's pictures are drawn for each refresh, by turn() and again()

private:
    static constexpr unsigned KEPT = 16;
    struct Asked { EGLuint64KHR id; int64_t wanted, handed; bool open, kept; };

    static int64_t ns_now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    // Right before the swap. drawn: when the chip got it to work on
    void put(EGLDisplay display, EGLSurface surface, int64_t wanted, int64_t drawn, bool kept)
    {
        if (wanted)
            presentation_time(display, surface, wanted);
        EGLuint64KHR id;
        if (next_frame_id(display, surface, &id))
            asked_[count_++ % KEPT] = {id, wanted, drawn, true, kept};
    }
    void hand_over(bool drawing)
    {
        const int64_t from = ns_now();
        const double worked = journal_debug() ? gpu_gles_thread_ms() : 0;
        if (able_)
            put(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW), held_wanted_, held_drawn_, true);
        const int64_t begun = ns_now();
        SDL_GL_SwapWindow(g_window);
        held_ = false;
        const int64_t now = ns_now();
        rhythm_.handed((double)(now - begun));
        if (!journal_debug())
            return;
        const double took = (double)(now - from) / 1e6, on_core = gpu_gles_thread_ms() - worked;
        swaps.all += took, swaps.worked += on_core;
        if (drawing)
            swaps.drawing += took, swaps.drawing_worked += on_core;
        swaps.later += (double)(from - held_drawn_) / 1e6;
    }
    // Whether the chip is done with the picture before the last one, or is within so many ns
    bool done(int64_t within)
    {
        if (before_ != EGL_NO_SYNC_KHR && wait_sync_(eglGetCurrentDisplay(), before_, 0, (EGLTimeKHR)within) == EGL_TIMEOUT_EXPIRED_KHR)
            return false;
        forget(before_);
        return true;
    }
    void forget(EGLSyncKHR &sync)
    {
        if (sync != EGL_NO_SYNC_KHR)
            destroy_sync_(eglGetCurrentDisplay(), sync);
        sync = EGL_NO_SYNC_KHR;
    }

    void begin(EGLDisplay display, EGLSurface surface)
    {
        surface_ = surface;
        pacer_.restart(), rhythm_.restart(), keeping_.restart();
        for (Asked &a : asked_)
            a.open = false;
        const char *have = eglQueryString(display, EGL_EXTENSIONS);
        held_ = false;
        forget(before_), forget(last_);
        make_sync_ = nullptr;
        if (have && strstr(have, "EGL_KHR_fence_sync")) {
            wait_sync_ = (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
            destroy_sync_ = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
            if (wait_sync_ && destroy_sync_)
                make_sync_ = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
        }
        if (!make_sync_)
            say("each picture is handed over at once: EGL has no fences");
        able_ = have && strstr(have, "EGL_ANDROID_presentation_time") && strstr(have, "EGL_ANDROID_get_frame_timestamps");
        if (able_) {
            presentation_time = (PFNEGLPRESENTATIONTIMEANDROIDPROC)eglGetProcAddress("eglPresentationTimeANDROID");
            next_frame_id = (PFNEGLGETNEXTFRAMEIDANDROIDPROC)eglGetProcAddress("eglGetNextFrameIdANDROID");
            timestamps = (PFNEGLGETFRAMETIMESTAMPSANDROIDPROC)eglGetProcAddress("eglGetFrameTimestampsANDROID");
            compositor = (PFNEGLGETCOMPOSITORTIMINGANDROIDPROC)eglGetProcAddress("eglGetCompositorTimingANDROID");
            auto told = (PFNEGLGETFRAMETIMESTAMPSUPPORTEDANDROIDPROC)eglGetProcAddress("eglGetFrameTimestampSupportedANDROID");
            able_ = presentation_time && next_frame_id && timestamps && compositor && told
                && eglSurfaceAttrib(display, surface, EGL_TIMESTAMPS_ANDROID, EGL_TRUE) && told(display, surface, EGL_DISPLAY_PRESENT_TIME_ANDROID);
            chip_told_ = able_ && journal_debug() && told(display, surface, EGL_RENDERING_COMPLETE_TIME_ANDROID);
        }
        say(able_ ? "pictures are given their refresh" : "pictures come when they are ready");
        eglGetError();
        // Android may keep the screen at 60 Hz to save the battery: it is told that more is wanted (from Android 11 on). The activity asks for
        // it in another way, see GameActivity.java.
        wanted_ = from_activity("wantedRefresh");
        window_ = (ANativeWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(g_window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
        if (wanted_ > 0)
            want(wanted_);
        wait_ = FIRST_WAIT, reminded_ = std::chrono::steady_clock::now();
        fit(refresh_now());
    }
    void want(float hertz)
    {
        static const auto ask = (int32_t (*)(ANativeWindow *, float, int8_t))window_function("ANativeWindow_setFrameRate");
        static const auto always = (int32_t (*)(ANativeWindow *, float, int8_t, int8_t))window_function("ANativeWindow_setFrameRateWithChangeStrategy");
        const int said = !window_ ? 0 : always ? always(window_, hertz, 0, 1) : ask ? ask(window_, hertz, 0) : 0;      // 1: even if the screen goes dark for a moment
        if (hertz > 0)
            say("asked the screen for %.0f Hz (%s%d)", hertz, !window_ ? "no window " : !always && !ask ? "no function " : "", said);
    }
    // Some phones let the screen fall to 60 Hz when nobody touches it, and leave it there: they are asked anew when a race begins and then, as
    // long as it does not help, less and less often. The same wish again is no news to Android, so it is taken back first.
    void remind(bool racing)
    {
        const auto now = std::chrono::steady_clock::now();
        const bool begins = racing && !raced_;
        raced_ = racing;
        if (wanted_ <= 0 || hertz_ > wanted_ * 0.97) {
            wait_ = FIRST_WAIT, reminded_ = now;
            return;
        }
        if (begins)
            wait_ = FIRST_WAIT;
        if (std::chrono::duration<double>(now - reminded_).count() < wait_)
            return;                                         // never more often: each time the screen may change its rate, and stand still for that
        if (!begins)
            wait_ = std::fmin(wait_ * 2, 60);
        reminded_ = now;
        want(0);
        want(wanted_);
        from_activity("askAgain");
    }
    // The program is not linked with this library, and so would not find its functions by the name alone.
    static void *window_function(const char *name)
    {
        static void *const library = dlopen("libnativewindow.so", RTLD_NOW);
        return library ? dlsym(library, name) : nullptr;
    }
    // A number that a static method of the activity gives; 0 if it cannot. On any thread.
    static float from_activity(const char *name)
    {
        JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
        static jclass activity;
        if (env && !activity)
            if (jobject object = (jobject)SDL_GetAndroidActivity()) {
                jclass local = env->GetObjectClass(object);
                activity = (jclass)env->NewGlobalRef(local);
                env->DeleteLocalRef(local);
                env->DeleteLocalRef(object);
            }
        const jmethodID method = env && activity ? env->GetStaticMethodID(activity, name, "()F") : nullptr;
        const float number = method ? env->CallStaticFloatMethod(activity, method) : 0;
        if (env && env->ExceptionCheck())
            env->ExceptionClear();
        return number;
    }
    // From refresh to refresh in ns, by the rate the screen is named by
    static double refresh_now()
    {
        const float hertz = from_activity("refresh");
        return hertz > 1 ? 1e9 / hertz : Pacer::BEAT;
    }
    // More pictures than the screen can show would only make the game wait.
    void fit(double refresh)
    {
        const double hertz = 1e9 / refresh, named = Pacer::in_a_beat(refresh);
        const bool fast = hertz > 105, each = between && (!chosen || (chosen == 120 && !fast && hertz > 62));
        const unsigned halves = chosen == 30 ? 4 : chosen == 60 || !fast ? 2 : 1;
        rhythm_.refresh(refresh);
        if (anew) {                             // always the same number of refreshes, so that it is even: 72 a second at 144 Hz, and 90 at 90
            base_ = chosen ? std::max(1u, (unsigned)(hertz / chosen + 0.1)) : 1;
            if (std::fabs(hertz / hertz_ - 1) > 0.03) {
                hertz_ = hertz;
                keeping_.restart();
                say("the screen has %.0f Hz: a race is drawn anew %.0f times a second", hertz, hertz / base_);
            }
            if (named <= 0 && length_)
                ev_set_beat(BEAT_NS), length_ = 0;
            g_picture_halves = 2, g_refresh_beats = 0;
            return;
        }
        if (std::fabs(hertz / hertz_ - 1) > 0.03) {
            hertz_ = hertz;
            say(each ? "the screen has %.0f Hz: a picture for each refresh" : "the screen has %.0f Hz: %u pictures a second", hertz, 120 / halves);
        }
        if (named <= 0 && length_)
            ev_set_beat(BEAT_NS), length_ = 0;
        g_picture_halves = halves;
        g_refresh_beats = !each ? 0 : named > 0 ? 1 / named : refresh / Pacer::BEAT;
    }
    void answers(EGLDisplay display, EGLSurface surface)
    {
        const EGLint length = EGL_COMPOSITE_INTERVAL_ANDROID, names[2] = {EGL_DISPLAY_PRESENT_TIME_ANDROID, EGL_RENDERING_COMPLETE_TIME_ANDROID};
        EGLnsecsANDROID time = 0, times[2] = {};
        if (count_ % (doubts_ ? 16 : 32) == 0 && compositor(display, surface, 1, &length, &time) && time > 1000000) {
            // The answer wavers, now and then as far as to another rate. A new one counts if the activity has been told of it too, or if it stays.
            const double refresh = (double)time;
            auto near = [&](double other) { return other > 0 && std::fabs(refresh / other - 1) < 0.03; };
            doubts_ = near(1e9 / hertz_) ? 0 : near(doubt_) ? doubts_ + 1 : 1;
            doubt_ = refresh;
            if (!doubts_ || doubts_ > 12 || near(refresh_now()))
                pacer_.refresh(refresh), fit(refresh), doubts_ = 0;
        }
        for (unsigned i = 0; i < KEPT; i++) {       // the oldest first
            Asked &a = asked_[(count_ + i) % KEPT];
            if (!a.open || (timestamps(display, surface, a.id, chip_told_ ? 2 : 1, names, times) && times[0] == EGL_TIMESTAMP_PENDING_ANDROID))
                continue;
            a.open = false;
            time = times[0];
            if (eglGetError() == EGL_SUCCESS && time > 0) {
                pacer_.shown(time, a.kept ? 0 : a.wanted), rhythm_.shown(time, a.kept ? a.wanted : 0);
                if (chip_told_ && a.kept)
                    chip_.picture(a.handed, times[1]);
            }
        }
    }

    // The picture that is drawn and not handed over yet, see again(), and when the chip is done with it and with the one before it
    static constexpr int64_t BETWEEN_LOOKS = 200000;    // ns
    bool held_ = false;
    int64_t held_wanted_ = 0, held_drawn_ = 0, looked_ = 0;
    EGLSyncKHR before_ = EGL_NO_SYNC_KHR, last_ = EGL_NO_SYNC_KHR;
    PFNEGLCREATESYNCKHRPROC make_sync_ = nullptr;       // without it none is put off
    PFNEGLCLIENTWAITSYNCKHRPROC wait_sync_ = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync_ = nullptr;

    PFNEGLPRESENTATIONTIMEANDROIDPROC presentation_time = nullptr;
    PFNEGLGETNEXTFRAMEIDANDROIDPROC next_frame_id = nullptr;
    PFNEGLGETFRAMETIMESTAMPSANDROIDPROC timestamps = nullptr;
    PFNEGLGETCOMPOSITORTIMINGANDROIDPROC compositor = nullptr;
    Pacer pacer_;
    Rhythm rhythm_;             // for what is drawn anew
    Keeping keeping_;
    unsigned base_ = 1;         // so many refreshes for each picture, if the phone keeps up
    int64_t wanted_at_ = 0;
    EGLSurface surface_ = EGL_NO_SURFACE;
    Asked asked_[KEPT] = {};
    unsigned count_ = 0;
    static constexpr double FIRST_WAIT = 2;     // seconds
    ANativeWindow *window_ = nullptr;
    float wanted_ = 0;          // the screen's rate that was asked for, 0: any will do
    std::chrono::steady_clock::time_point reminded_;
    double wait_ = FIRST_WAIT;
    bool raced_ = false;
    double moment_ = 0, hertz_ = 1, doubt_ = 0;
    unsigned doubts_ = 0;       // so many times in a row the refresh was told to be as long as doubt_, and not as hertz_ says
    u64 length_ = 0;
    bool able_ = false, chip_told_ = false;
    ChipTimes chip_;
} g_shows;

// For the debug mode: a line each second about the pictures and the sound, and one for each change of the buttons.
class Seconds {
public:
    // apart: the thread for the drawing is running, and p tells who waited for whom
    // swaps: what was done of handing over since the last one, perhaps of the picture before
    void picture(const Shows::Swaps &swaps, const GpuQueue::Picture &p, bool apart, double hertz, double ahead)
    {
        const double waited_ms = swaps.all;
        const auto now = std::chrono::steady_clock::now();
        const double since = std::chrono::duration<double, std::milli>(now - last_).count();
        last_ = now;
        if (p.kept && !p.first)
            again_[p.way]++, took_[p.way] += p.drawn_ms;
        known_ += p.memory.known, polygons_ += p.way == p.REMEMBERED ? p.polygons : 0, checked_ += p.memory.checked, wrong_ += p.memory.wrong;
        quick_ += p.memory.quick, by_hand_ += p.memory.by_hand, cut_ += p.memory.cut, through_ += p.memory.through, hidden_ += p.memory.hidden;
        if (again_[0] + again_[1] + again_[2] >= 1000) {
            say("shown again: %.2f ms a picture from memory (%d), %.2f anew (%d); %d of %d polygons remembered; %d compared, %d wrong", took_[1] / std::max(again_[1], 1),
                again_[1], took_[0] / std::max(again_[0], 1), again_[0], known_ / std::max(again_[1], 1), polygons_ / std::max(again_[1], 1), checked_, wrong_);
            const int remembered = again_[1];
            for (int i = 0; i < 3; i++)
                again_[i] = 0, took_[i] = 0;
            if (quick_ + by_hand_)
                say("shown again: %d polygons all at once, %d one by one (%d near the camera or flat, %d seen through), %d not to be seen", quick_ / std::max(remembered, 1), by_hand_ / std::max(remembered, 1),
                    cut_ / std::max(remembered, 1), through_ / std::max(remembered, 1), hidden_ / std::max(remembered, 1));
            known_ = polygons_ = checked_ = wrong_ = quick_ = by_hand_ = cut_ = through_ = hidden_ = 0;
        }
        if (p.racing && apart)
            parts(p, swaps);
        gpu_gles_times = {};
        if (since < 1000)       // else the game was away or paused, or this is the first one
            longest_ = std::max(longest_, since), all_ += since, waited_ += waited_ms, pictures_++, game_ += p.first ? p.game_ms : 0, idle_ += p.idle_ms, drawn_ += p.drawn_ms, firsts_ += p.first, behind_ += p.behind;
        if (all_ < 1000)
            return;
        say("%s: %d pictures a second, the longest %.1f ms; each %.1f ms, %.1f of them waiting for the screen; %u draws, %u changes to the textures; %d ms of sound wait; screen %.0f Hz",
            p.racing ? "race" : "menu", (int)std::lround(pictures_ * 1000 / all_), longest_, all_ / pictures_, waited_ / pictures_,
            gpu_gles_work.batches / (unsigned)pictures_, gpu_gles_work.turns / (unsigned)pictures_, sound_ms.load(), hertz);
        if (apart)
            say("second core: %.1f ms for the drawing of a picture, %d of them the game's own; the game waited %.1f ms for it, and it %.1f ms for the game or the screen; %.1f steps behind, begun %.1f refreshes ahead", drawn_ / pictures_, firsts_, game_ / std::max(firsts_, 1), idle_ / pictures_, behind_ / pictures_, ahead);
        gpu_gles_work = {};
        longest_ = all_ = waited_ = game_ = idle_ = drawn_ = behind_ = 0, pictures_ = firsts_ = 0;
    }
    void buttons(int port, const HostPad &pad)
    {
        const int now = pad.connected ? pad.buttons : -1;
        if (now == held_[port])
            return;
        held_[port] = now;
        if (now < 0)
            say("pad %d: none", port + 1);
        else
            say("pad %d: %04x", port + 1, now);
    }
    std::atomic<int> sound_ms{0};

private:
    // Where the time for the drawing goes, a few lines for every thousand pictures of a race: of those that the game has made, and of those that
    // are shown again.
    struct Parts {
        double all = 0, worked = 0, order = 0, send = 0, draw = 0, last = 0, swap = 0, swap_worked = 0;
        double places = 0, corners = 0, numbers = 0;
        double again = 0, made = 0, runs = 0;
        double alone = 0, went_on = 0, looked = 0, found = 0;
        int pictures = 0;
    } parts_[2];
    double played_ = 0, later_ = 0;
    int put_off_ = 0, at_last_ = 0, emptied_ = 0, filled_ = 0;
    void parts(const GpuQueue::Picture &p, const Shows::Swaps &swaps)
    {
        const GpuTimes &t = gpu_gles_times;
        Parts &to = parts_[!p.first];
        to.pictures++, to.all += p.drawn_ms, to.worked += p.worked_ms, to.swap += swaps.all;
        to.order += t.order, to.send += t.send, to.draw += t.draw, to.last += t.last;
        to.places += t.places, to.corners += t.corners, to.numbers += t.numbers;
        to.again += t.again, to.made += t.made, to.runs += t.runs;
        to.swap_worked += swaps.worked, to.alone += t.alone, to.went_on += t.went_on, to.looked += t.looked, to.found += t.found;
        played_ += p.first && p.played_ms < 200 ? p.played_ms : 0;     // more than that was the loading
        put_off_ += swaps.put_off, at_last_ += swaps.at_last, later_ += swaps.later;
        emptied_ += (int)t.emptied, filled_ = std::max(filled_, t.filled);
        if (parts_[0].pictures + parts_[1].pictures < 1000)
            return;
        const int core = sched_getcpu();
        int khz = 0;
        char path[80];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", core);
        if (FILE *f = fopen(path, "r")) {
            if (fscanf(f, "%d", &khz) != 1)
                khz = 0;
            fclose(f);
        }
        for (int i = 0; i < 2; i++) {
            const Parts &a = parts_[i];
            const double n = a.pictures;
            if (!a.pictures)
                continue;
            say("parts, %s (%d): %.2f ms, on a core for %.2f of them; the polygons %.2f, their order %.2f, sending %.2f, draws %.2f, into the window %.2f; then the swap %.2f, on a core for %.2f",
                i ? "shown again" : "new", a.pictures, a.all / n, a.worked / n, (a.all - a.order - a.send - a.draw - a.last) / n, a.order / n, a.send / n, a.draw / n, a.last / n, a.swap / n, a.swap_worked / n);
            say("parts, %s: sent %.0f KB of places, %.0f of corners, %.0f of numbers; %.0f corners were on the chip, %.0f not; %.1f draws parted; %.0f polygons one by one, %.0f of them went on; %.0f textures asked for, %.0f found",
                i ? "shown again" : "new", a.places / n / 1024, a.corners / n / 1024, a.numbers / n / 1024, a.again / n, a.made / n, a.runs / n, a.alone / n, a.went_on / n, a.looked / n, a.found / n);
        }
        say("parts: the game's thread was on a core for %.2f ms a picture of its own; the moving of all points alone takes %.2f ms; now on core %d at %d MHz",
            played_ / std::max(parts_[0].pictures, 1), g_queue ? g_queue->moving_ms : 0, core, khz / 1000);
        say("parts: %d of %d pictures were handed over while the next one was drawn, %d of them only before that went to the chip; all of them %.2f ms after they were drawn",
            put_off_, parts_[0].pictures + parts_[1].pictures, at_last_, later_ / (parts_[0].pictures + parts_[1].pictures));
        say("parts: the smooth textures took up to %d of 1000 of their room, and were made anew %d times", filled_, emptied_);
        parts_[0] = parts_[1] = Parts(), played_ = later_ = 0, put_off_ = at_last_ = emptied_ = filled_ = 0;
    }

    std::chrono::steady_clock::time_point last_;
    double longest_ = 0, all_ = 0, waited_ = 0, game_ = 0, idle_ = 0, drawn_ = 0, behind_ = 0;
    int pictures_ = 0, firsts_ = 0, held_[2] = {-1, -1};
    double took_[3] = {};       // by GpuQueue::Picture::Way, of those that were shown again
    int again_[3] = {}, known_ = 0, polygons_ = 0, checked_ = 0, wrong_ = 0, quick_ = 0, by_hand_ = 0, cut_ = 0, through_ = 0, hidden_ = 0;
} g_seconds;

bool g_show_fps = false;
FpsCounter g_fps;                       // the drawing thread's, as g_shows

// SDL's own complaints belong in game.log too.
void SDLCALL sdl_log(void *, int, SDL_LogPriority, const char *message) { say("SDL: %s", message); }

void message(const std::string &what)
{
    host_log(what.c_str());
    journal_keep();
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, TITLE, what.c_str(), g_window))
        say("no message box: %s", SDL_GetError());
}

void window_size()
{
    int w = 0, h = 0;
    if (SDL_GetWindowSizeInPixels(g_window, &w, &h) && w > 0 && h > 0) {
        gpu_gles_window(w, h);
        if (g_look.wide)            // the window's shape against 4:3
            gpu_wide(4.0f * (float)h / (3.0f * (float)w));
    }
}

// A picture is drawn: shows it, on the thread that drew it.
void show(const GpuQueue::Picture &p, bool apart)
{
    if (p.kept) {
        g_shows.again(gpu_gles_times.waited);
    } else {
        g_shows.ask(p.moment, p.racing);
        const double worked = journal_debug() ? gpu_gles_thread_ms() : 0;
        const auto from = std::chrono::steady_clock::now();
        SDL_GL_SwapWindow(g_window);
        const double took = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - from).count();
        g_shows.handed(took);
        g_shows.swaps.all += took / 1e6, g_shows.swaps.worked += journal_debug() ? gpu_gles_thread_ms() - worked : 0;
    }
    if (g_show_fps) {
        g_fps.picture(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        gpu_gles_fps(g_fps.shown());
    }
    if (journal_debug()) {
        GpuQueue::Picture alone = p;            // without the one before, if that was handed over in the time for this one
        alone.drawn_ms -= g_shows.swaps.drawing, alone.worked_ms -= g_shows.swaps.drawing_worked, alone.idle_ms -= g_shows.swaps.resting;
        g_seconds.picture(g_shows.swaps, alone, apart, g_shows.hertz(), g_shows.ahead());
    }
    g_shows.swaps = {};
}

// The GL context is the drawing thread's from here on, and with it all of gpu_gles.h, g_shows and most of g_seconds. If that cannot be, it all
// stays here, as without a second core.
void give_drawing()
{
    g_context = SDL_GL_GetCurrentContext();
    if (!g_context)
        return;
    g_shows.ready();
    SDL_GL_MakeCurrent(g_window, nullptr);
    const bool given = g_queue->start({
        [] {
            if (SDL_GL_MakeCurrent(g_window, g_context))
                return true;
            say("no context on the second core: %s", SDL_GetError());
            return false;
        },
        [](const GpuQueue::Picture &p) { show(p, true); },
        [] {
            g_shows.hand_over_now(false);
            SDL_GL_MakeCurrent(g_window, nullptr);
            SDL_CleanupTLS();
        },
        [] { return g_shows.turn(); },
        [] { g_shows.meanwhile(); },
        [] { g_shows.hand_over_now(false); },
    });
    if (given)
        return;
    // Then a race is drawn once for each picture that is shown, as it was before there was redraw.h.
    say("the drawing stays with the game");
    g_second_core = g_shows.anew = false;
    g_fast = nullptr;
    gpu_fast(false);
    g_shows.restart();
    if (!SDL_GL_MakeCurrent(g_window, g_context))
        say("no context: %s", SDL_GetError());
}

// Waits until all is drawn and shown, and has the context back.
void take_drawing()
{
    if (!g_queue || !g_queue->running())
        return;
    g_queue->stop();
    g_fps.restart();
    if (!SDL_GL_MakeCurrent(g_window, g_context))
        say("no context: %s", SDL_GetError());
}

// SDL's Android backend blocks inside the event pump while the app is away (SDL_HINT_ANDROID_BLOCK_ON_PAUSE). The events about
// leaving and coming back are not queued: a watch gets them, on the pumping thread, which is the game's. At "will enter background"
// the context is still current (SDL lets go of it right after); at "did enter foreground" SDL has made it current again, or has
// made a new one and said so with "render device reset" just before.
bool SDLCALL lifecycle(void *, SDL_Event *event)
{
    switch (event->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
        if (!g_suspended) {
            take_drawing();     // SDL lets go of the context of this thread only
            say("to the background");
            g_suspended = true;
            g_context_lost = false;
            port_pause();
            gpu_gles_suspend();
            g_shows.restart();
            g_fps.restart();
        }
        break;
    case SDL_EVENT_RENDER_DEVICE_RESET:
        g_context_lost = true;
        break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        if (g_suspended) {
            say("back%s", g_context_lost ? ", the GL context was lost" : "");
            g_suspended = false;
            if (!SDL_GL_GetCurrentContext() && !SDL_GL_MakeCurrent(g_window, g_context))       // the surface was gone before it could be taken back
                g_context_lost = SDL_GL_CreateContext(g_window) != nullptr;
            SDL_GL_SetSwapInterval(1);
            g_no_graphics = !SDL_GL_GetCurrentContext() || !gpu_gles_resume(g_context_lost);
            g_redraw = true;
            window_size();
            port_resume();
        }
        break;
    default:
        break;
    }
    return true;
}

// SDL keeps a sum of Android's descriptor in the pad's GUID.
bool is_chosen(SDL_JoystickID pad, int port)
{
    Uint16 sum = 0;
    SDL_GetJoystickGUIDInfo(SDL_GetGamepadGUIDForID(pad), nullptr, nullptr, nullptr, &sum);
    return !g_chosen[port].empty() && sum == SDL_crc16(0, g_chosen[port].data(), g_chosen[port].size());
}

// SDL takes a TV's remote for a gamepad, and it is always the first one there. The launcher's rule decides (GamepadSlots.java); the remote's
// keys are the activity's.
bool is_gamepad(SDL_JoystickID pad)
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity)
        return true;
    Uint16 sum = 0;
    SDL_GetJoystickGUIDInfo(SDL_GetGamepadGUIDForID(pad), nullptr, nullptr, nullptr, &sum);
    jclass type = env->GetObjectClass(activity);
    bool yes = true;
    if (jmethodID id = env->GetMethodID(type, "isGamepad", "(I)Z"))
        yes = env->CallBooleanMethod(activity, id, (jint)sum);
    env->ExceptionClear();
    env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
    return yes;
}

// A pad goes to the port it is chosen for, or takes the first free one that waits for none, and keeps it till it is gone; a third one waits
// for a port to come free. The launcher shows the same (GamepadSlots.java).
void assign_pads()
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; i++) {
        SDL_Gamepad *open = SDL_GetGamepadFromID(ids[i]);
        if ((open && (open == g_pads[0] || open == g_pads[1])) || !is_gamepad(ids[i]))
            continue;
        int port = -1;
        for (int p = 1; p >= 0; p--)
            if (!g_pads[p] && g_chosen[p].empty())
                port = p;
        for (int p = 0; p < 2; p++)
            if (!g_pads[p] && is_chosen(ids[i], p))
                port = p;
        if (port < 0)
            continue;
        g_pads[port] = SDL_OpenGamepad(ids[i]);
        if (g_pads[port])
            say("gamepad \"%s\" is port %d", SDL_GetGamepadName(g_pads[port]), port);
        else
            say("gamepad not opened: %s", SDL_GetError());
    }
    SDL_free(ids);
}

// SDL asks Android for its devices every three seconds only, and till then a lost pad steers on with what it held last. Not from the UI thread
// that knows it: this asking takes the monitor of SDL's Java class, and SDL's own thread takes the joysticks' lock before that one.
void look_for_lost_pads()
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env)
        return;
    SDL_LockJoysticks();
    if (jclass type = env->FindClass("org/libsdl/app/SDLControllerManager")) {
        if (jmethodID id = env->GetStaticMethodID(type, "pollInputDevices", "()V"))
            env->CallStaticVoidMethod(type, id);
        env->DeleteLocalRef(type);
    }
    env->ExceptionClear();
    SDL_UnlockJoysticks();
}

void events()
{
    if (g_device_gone.exchange(false))
        look_for_lost_pads();           // it is among the events then
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_EVENT_QUIT:
            // The activity is being destroyed. port_run() does not come back, so the process ends here.
            say("quit");
            _exit(0);
        case SDL_EVENT_GAMEPAD_ADDED:
            assign_pads();
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            for (int port = 0; port < 2; port++) {
                if (g_pads[port] && SDL_GetGamepadID(g_pads[port]) == event.gdevice.which) {
                    say("gamepad of port %d is gone", port);
                    SDL_CloseGamepad(g_pads[port]);
                    g_pads[port] = nullptr;
                    if (port == 0)
                        g_gone = 60;
                }
            }
            assign_pads();
            break;
        case SDL_EVENT_KEY_DOWN:
            // Back of a gamepad that has it for a button (the phone's own opens the pause, GameActivity) is the menus' way back. Down
            // and up come together, so it is held here for long enough that the game sees it.
            if (event.key.scancode == SDL_SCANCODE_AC_BACK && !event.key.repeat)
                g_back = 6;
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (!g_suspended)
                take_drawing(), window_size();
            g_redraw = true;
            break;
        default:
            break;
        }
    }
}

// Calls a method of the activity that takes nothing or, with "(Z)V", a yes or no.
void tell_activity(const char *method, const char *signature, bool what = false)
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity)
        return;
    jclass type = env->GetObjectClass(activity);
    if (jmethodID id = env->GetMethodID(type, method, signature))
        env->CallVoidMethod(activity, id, (jboolean)what);
    env->ExceptionClear();
    env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
}

// The pause of the launcher's window: the game stands till it is closed.
void stay_paused()
{
    say("paused");
    take_drawing();
    port_pause();
    if (g_sound)
        SDL_PauseAudioStreamDevice(g_sound);    // or the phone would hear what waits to its end, and the sound break when it goes on
    SDL_EnableScreenSaver();                    // the screen may go dark as ever: SDL keeps it lit while its window is there
    while (g_paused) {
        SDL_Delay(10);
        events();
        if (g_no_graphics)
            break;                      // the next pump() says so
        if (g_redraw && !g_suspended) {
            gpu_gles_again();
            SDL_GL_SwapWindow(g_window);
            g_redraw = false;
        }
    }
    SDL_DisableScreenSaver();
    if (g_sound)
        SDL_ResumeAudioStreamDevice(g_sound);
    port_resume();
    say("goes on");
}

void pump()
{
    static bool racing = false;
    events();
    if (g_ending)
        return;                         // or it would be stopped once more for want of graphics, with a second message
    if (racing != port_racing())
        tell_activity("setRacing", "(Z)V", racing = !racing);   // the buttons on the screen change their places
    if (g_no_graphics)
        host_stop(words(Text::stopped_graphics));
    if (g_paused)
        stay_paused();
    if (g_second_core && !g_queue->running() && !g_no_graphics && !g_suspended)
        give_drawing();                 // at the start, and after it was taken back above
}

uint16_t gamepad_buttons(SDL_Gamepad *pad)
{
    static const struct { SDL_GamepadButton sdl; uint16_t psx; } map[] = {
        {SDL_GAMEPAD_BUTTON_BACK, 0x0001},          {SDL_GAMEPAD_BUTTON_LEFT_STICK, 0x0002},
        {SDL_GAMEPAD_BUTTON_RIGHT_STICK, 0x0004},   {SDL_GAMEPAD_BUTTON_START, 0x0008},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0010},       {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0020},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0040},     {SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0080},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0400}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0800},
        {SDL_GAMEPAD_BUTTON_NORTH, 0x1000},         {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
        {SDL_GAMEPAD_BUTTON_SOUTH, 0x4000},         {SDL_GAMEPAD_BUTTON_WEST, 0x8000},
    };
    uint16_t buttons = 0;
    for (const auto &b : map)
        if (SDL_GetGamepadButton(pad, b.sdl))
            buttons |= b.psx;
    if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000)
        buttons |= 0x0100;
    if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000)
        buttons |= 0x0200;
    return buttons;
}

uint16_t keyboard_buttons()
{
    static const struct { SDL_Scancode key; uint16_t psx; } map[] = {
        {SDL_SCANCODE_RSHIFT, 0x0001}, {SDL_SCANCODE_BACKSPACE, 0x0001}, {SDL_SCANCODE_RETURN, 0x0008},
        {SDL_SCANCODE_UP, 0x0010},     {SDL_SCANCODE_RIGHT, 0x0020},     {SDL_SCANCODE_DOWN, 0x0040},
        {SDL_SCANCODE_LEFT, 0x0080},   {SDL_SCANCODE_1, 0x0100},         {SDL_SCANCODE_3, 0x0200},
        {SDL_SCANCODE_Q, 0x0400},      {SDL_SCANCODE_E, 0x0800},         {SDL_SCANCODE_W, 0x1000},
        {SDL_SCANCODE_D, 0x2000},      {SDL_SCANCODE_S, 0x4000},         {SDL_SCANCODE_A, 0x8000},
    };
    int count = 0;
    const bool *down = SDL_GetKeyboardState(&count);
    uint16_t buttons = 0;
    for (const auto &k : map)
        if ((int)k.key < count && down[k.key])
            buttons |= k.psx;
    return buttons;
}

// -32768..32767 to 0..255 with 80h in the middle
uint8_t stick(SDL_Gamepad *pad, SDL_GamepadAxis axis) { return (uint8_t)((SDL_GetGamepadAxis(pad, axis) + 32768) >> 8); }

void close_window()
{
    SDL_GL_DestroyContext(SDL_GL_GetCurrentContext());
    SDL_DestroyWindow(g_window);
    g_window = nullptr;
}

bool open_window(int gles)
{
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, gles);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);      // the game sorts its primitives itself
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    // full screen is immersive on Android: the system's bars are hidden
    g_window = SDL_CreateWindow(TITLE, 1280, 720, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
    if (!g_window || !SDL_GL_CreateContext(g_window)) {
        say("no window or context of OpenGL ES %d: %s", gles, SDL_GetError());
        return false;
    }
    if (!SDL_GL_SetSwapInterval(1))
        say("no vsync: %s", SDL_GetError());
    // what a report of a picture gone wrong has to say
    if (const auto text = (const char *(*)(unsigned))SDL_GL_GetProcAddress("glGetString"))
        say("%s, %s, driver %s; drawn with OpenGL ES %d", text(0x1F00), text(0x1F01), text(0x1F02), gles);
    return true;
}

// With the chosen version, or, where that does not start, with the other one.
GpuBackend *open_graphics(int gles, int scale, const GpuBetter &better)
{
    for (int version : {gles, 5 - gles}) {
        if (open_window(version))
            if (GpuBackend *gpu = gpu_gles_create(scale, version == 2, better))
                return gpu;
        close_window();
    }
    return nullptr;
}

void open_sound()
{
    // Nearly every phone's sound chip runs at 48000, and Android has its short way to it only for sound that comes at that rate.
    const SDL_AudioSpec game = {SDL_AUDIO_S16, 2, SoundQueue::RATE}, phone = {SDL_AUDIO_S16, 2, 48000};
    SDL_AudioDeviceID device = 0;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) && (device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &phone)))
        g_sound = SDL_CreateAudioStream(&game, &phone);
    if (!g_sound || !SDL_BindAudioStream(device, g_sound))
        say("no sound: %s", SDL_GetError());
}

// Ends the activity, and with it the process. Leaving at once instead would make Android start the activity again.
[[noreturn]] void end_game()
{
    g_ending = true;
    tell_activity("gameOver", "()V");
    // The activity's destruction arrives as a quit event, which pump() ends the process on.
    for (int i = 0; i < 300; i++) {
        if (SDL_IsMainThread())
            pump();
        SDL_Delay(10);
    }
    _exit(1);
}

}  // namespace

extern "C" JNIEXPORT void JNICALL Java_dev_nfs3ps1_port_GameActivity_nativeSetButtons(JNIEnv *, jclass, jint mask)
{
    g_touch.store((uint32_t)mask, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL Java_dev_nfs3ps1_port_GameActivity_nativeSetPaused(JNIEnv *, jclass, jboolean paused)
{
    g_paused = paused != 0;
}

extern "C" JNIEXPORT void JNICALL Java_dev_nfs3ps1_port_GameActivity_nativeDeviceGone(JNIEnv *, jclass)
{
    g_device_gone = true;
}

void host_log(const char *line) { journal_line(line); }

void host_stop(const char *why)
{
    say("stopped: %s", why);
    message(words(Text::stopped, {why}));
    end_game();
}

static void read_pad(int port, HostPad &pad)
{
    // Called also while no picture is drawn: the system has to be answered then too.
    pump();
    pad.connected = false;
    pad.buttons = 0;
    pad.right_x = pad.right_y = pad.left_x = pad.left_y = 0x80;
    if (port < 0 || port > 1)
        return;
    if (SDL_Gamepad *g = g_pads[port]) {
        pad.connected = true;
        pad.buttons = gamepad_buttons(g);
        pad.right_x = stick(g, SDL_GAMEPAD_AXIS_RIGHTX);
        pad.right_y = stick(g, SDL_GAMEPAD_AXIS_RIGHTY);
        pad.left_x = stick(g, SDL_GAMEPAD_AXIS_LEFTX);
        pad.left_y = stick(g, SDL_GAMEPAD_AXIS_LEFTY);
    }
    if (port == 0) {
        // The screen and the keyboard are the first player's, so that pad is always there. But a gamepad that is lost is reported for a
        // moment, and the game stops a race for it by itself.
        if (g_gone > 0) {
            g_gone--;
            pad.connected = false;
            return;
        }
        pad.connected = true;
        pad.buttons |= (uint16_t)g_touch.load(std::memory_order_relaxed) | keyboard_buttons();
        if (g_back > 0) {
            g_back--;
            pad.buttons |= 0x1000;      // Triangle
        }
    }
}

void host_pad(int port, HostPad &pad)
{
    read_pad(port, pad);
    if (journal_debug() && (port == 0 || port == 1))
        g_seconds.buttons(port, pad);
}

void host_sound(const int16_t *samples, int count)
{
    constexpr int PAIR = 4;
    static SoundQueue queue;
    if (!g_sound)
        return;
    const int waiting = std::max(0, SDL_GetAudioStreamQueued(g_sound)) / PAIR;
    g_seconds.sound_ms = waiting * 1000 / SoundQueue::RATE;
    queue.next(waiting, samples, count);
    SDL_SetAudioStreamFrequencyRatio(g_sound, (float)(ev_speed() + queue.speed - 1));
    if (!queue.out.empty())
        SDL_PutAudioStreamData(g_sound, queue.out.data(), (int)queue.out.size() * 2);
}

void host_frame()
{
    GpuQueue::Picture p;
    p.moment = port_moment(), p.racing = port_racing();
    if (g_queue && g_queue->running())
        g_queue->picture(p);
    else
        g_shows.ready(), show(p, false);
    pump();
}

// --image PATH, --scale N, --exact, --detail, --far 2 or 4, --wide or --stretch, --rate 30, 60, 120 or 0 (pictures a second in a race; 0: as many as the screen shows), --no-movies, --pad1 and --pad2
// with a gamepad's descriptor, --gles2, --full-colour, --soft-textures, --soft-edges, --soft-holes, --sharp-gauges, --soft-lights, --haze,
// --television, --draw-hidden (gpu_gles_skip_hidden() off), --debug (journal.h): the launcher's settings (GamePreferences.java). --text TEXT, one after another: those of texts.h in the launcher's language (Texts.java). --note TEXT goes to the log
int main(int argc, char *argv[])
{
    int scale = 1, rate = 60, gles = 3, texts = 0;
    bool exact = false, stretch = false, debug = false;
    GpuBetter better;
    GpuExtras extras;
    std::string image, note;
    g_look.both = true;                 // the player chooses how far, for one and for two
    for (int i = 1; i < argc; i++) {
        const std::string option = argv[i];
        if (option == "--scale" && i + 1 < argc)
            scale = SDL_atoi(argv[++i]);
        else if (option == "--image" && i + 1 < argc)
            image = argv[++i];
        else if ((option == "--pad1" || option == "--pad2") && i + 1 < argc)
            g_chosen[option == "--pad2"] = argv[++i];
        else if (option == "--rate" && i + 1 < argc)
            rate = SDL_atoi(argv[++i]);
        else if (option == "--gles2")
            gles = 2;
        else if (option == "--full-colour")
            better.full_colour = true;
        else if (option == "--soft-textures")
            better.soft_textures = extras.soft_flat = true;
        else if (option == "--soft-edges")
            better.soft_edges = true;
        else if (option == "--soft-holes")
            better.soft_holes = extras.soft_holes = true;
        else if (option == "--sharp-gauges")
            better.sharp = extras.sharp = true;
        else if (option == "--soft-lights")
            extras.soft_lights = true;
        else if (option == "--haze")
            better.haze = extras.haze = true;
        else if (option == "--television")
            better.television = true;
        else if (option == "--draw-hidden")
            gpu_gles_skip_hidden(false);
        else if (option == "--no-movies")
            g_movies = false;
        else if (option == "--exact")
            exact = true;
        else if (option == "--detail")
            g_look.detail = true;
        else if (option == "--far" && i + 1 < argc)
            g_look.reach = std::clamp(SDL_atoi(argv[++i]), 1, 4);
        else if (option == "--wide")
            g_look.wide = true;
        else if (option == "--stretch")
            stretch = true;
        else if (option == "--text" && i + 1 < argc && texts < (int)Text::COUNT)
            g_texts[texts++] = argv[++i];
        else if (option == "--note" && i + 1 < argc)
            note = argv[++i];
        else if (option == "--show-fps")
            g_show_fps = true;
        else if (option == "--debug")
            debug = true;
    }
    g_shows.chosen = rate == 0 || rate == 30 || rate == 120 ? rate : 60, g_shows.between = exact;
    gpu_gles_true_depth(exact);
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");     // all pads through Android: is_chosen() knows them by its descriptor
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");

    const char *external = SDL_GetAndroidExternalStoragePath();     // getExternalFilesDir(null); it makes the folder
    const std::string folder = std::string(external ? external : SDL_GetAndroidInternalStoragePath()) + "/";
    journal_open((folder + "game.log").c_str(), debug);
    SDL_SetLogOutputFunction(sdl_log, nullptr);
    say("start, folder %s, scale %d%s%s%s%s%s", folder.c_str(), scale, exact ? ", exact points" : "", g_look.detail ? ", full detail" : "",
        g_look.reach == 1 ? "" : g_look.reach == 2 ? ", twice as far" : ", four times as far", g_look.wide ? ", wide" : "", stretch ? ", stretched" : "");
    if (!note.empty())
        say("%s", note.c_str());
    say("extras:%s%s%s%s", extras.haze ? " haze" : "", extras.soft_lights ? " soft-lights" : "", extras.sharp ? " sharp-gauges" : "", extras.soft_holes ? " soft-holes" : "");
    say("pictures a second: %s%s", g_shows.chosen ? std::to_string(g_shows.chosen).c_str() : "as many as the screen shows", g_movies ? "" : ", no movies");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        message(words(Text::start_failed, {SDL_GetError()}));
        return 1;
    }

    Disc *disc = nullptr;
    std::string error;
    if (!image.empty())
        disc = disc_open(image.c_str(), error);
    if (!disc) {
        message(image.empty() ? words(Text::start_no_image) : words(Text::start_failed, {error}));
        SDL_Quit();
        return 1;
    }
    say("image %s", image.c_str());
    card_insert(0, folder + "card1.mcr");
    card_insert(1, folder + "card2.mcr");

    GpuBackend *gpu = open_graphics(gles, scale, better);
    if (!gpu) {
        message(words(Text::start_no_graphics));
        disc_close(disc);
        SDL_Quit();
        return 1;
    }
    open_sound();
    window_size();
    gpu_gles_stretch(stretch);
    if (rate != 30 && SDL_GetNumLogicalCPUCores() > 1) {
        g_queue = new GpuQueue(*gpu);
        gpu_gles_before_draws = [] { g_shows.hand_over_now(true); };
        g_queue->measures = journal_debug();
        g_second_core = g_shows.anew = true;
        gpu = g_queue;
        g_fast = g_queue;
    }
    say("the drawing is on %s core", g_second_core ? "a second" : rate != 30 ? "the only" : "the game's");
    gpu_init(gpu);
    gpu_exact(exact);
    gpu_fast(g_second_core);
    extras.soft_flat = extras.soft_flat && gpu_gles_is.soft_textures;
    gpu_extras(extras);
    SDL_AddEventWatch(lifecycle, nullptr);
    pump();     // the pads that are there already
    port_run(disc);
}
