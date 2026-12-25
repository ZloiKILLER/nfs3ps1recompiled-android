// The way out of a race for tests/test_queue.py: a game that keeps some pictures (GpuQueue::keep()) and then shows a menu's, and a thread whose
// waits for the screen are as long as they are told to be. Prints how it went.
//   queue_run TURN SHOW     ms that Calls::next and Calls::show take
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "gpu_queue.h"

struct Nothing : GpuBackend {
    void triangle(const GpuStyle &, const GpuVertex[3]) override {}
    void rect(const GpuStyle &, const GpuVertex &, int, int) override {}
    void line(const GpuStyle &, const GpuVertex &, const GpuVertex &) override {}
    void fill(int, int, int, int, uint16_t) override {}
    void upload(int, int, int, int, const uint16_t *) override {}
    void copy(int, int, int, int, int, int) override {}
    void read(int, int, int, int, uint16_t *) override {}
    void present(const GpuDisplay &) override {}
} nothing;

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void rest(double ms) { std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms)); }

int main(int, char *argv[])
{
    const double turn = atof(argv[1]), show = atof(argv[2]);
    std::atomic<int> turns{0}, kept{0}, menus{0};
    GpuQueue q(nothing);
    q.start({[] { return true; },
             [&](const GpuQueue::Picture &p) { p.kept ? kept++ : menus++; if (show > 0) rest(show); },
             [] {},
             [&] { turns++; if (turn > 0) rest(turn); const double t = now(); return GpuQueue::When{t + 0.02, t}; }});
    double longest = 0;
    int late = 0;
    constexpr int ROUNDS = 20, PICTURES = 4, MENUS = 5;
    for (int round = 0; round < ROUNDS; round++) {
        Scene s;
        for (int i = 0; i < PICTURES; i++) {
            q.fill(0, 0, 320, 240, 0);
            s.step = i * 2, s.time = now(), s.anew = !i, s.turned = true;
            q.note(s);
            q.present(GpuDisplay());
            q.keep(GpuQueue::Picture(), s);
            rest(i == PICTURES - 1 && round % 2 ? 60 : 10);      // the last one waits for its time still, or is shown already
        }
        for (int i = 0; i < MENUS; i++) {
            q.fill(0, 0, 320, 240, 0);
            q.present(GpuDisplay());
            const double from = now();
            q.picture(GpuQueue::Picture());
            if ((now() - from) * 1e3 > longest)
                longest = (now() - from) * 1e3;
            if (!i)
                turns = 0;
            rest(3);
        }
        late += turns > 1;                  // the one that may have begun before
    }
    q.finish();
    printf("%d of %d menus' pictures shown, %d of the race; the thread took them for a race's %d times; the longest wait %.0f ms\n", menus.load(), ROUNDS * MENUS, kept.load(), late, longest);
    q.stop();
}
