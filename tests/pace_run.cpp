// pace.h against a screen played here. pace_run HERTZ PART WORK LATE HALVES DRIFT PACED PLACES:
//   HERTZ the screen, PART where in a refresh the first beat falls (0 to 1), WORK ms from the show to a picture that can be taken,
//   LATE every so many pictures one is drawn 6 ms too long (0: none), HALVES of a beat for each picture (1: 120 a second), DRIFT: the screen's refresh is so many millionths
//   longer than its name says, PACED 0 or 1, PLACES in the screen's queue:
//   with all of them taken the game waits. The period that Android tells wavers by 1.5 percent, more than on the S20+.
// Prints how many refreshes each picture stayed, and the mean time from its beat to the screen in ms.
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <random>
#include <vector>

#include "pace.h"

int main(int argc, char **argv)
{
    if (argc != 9)
        return 2;
    const double refresh = 1e9 / atof(argv[1]) * (1 + atof(argv[6]) / 1e6), first = atof(argv[2]) * refresh, work = atof(argv[3]) * 1e6;
    const int late = atoi(argv[4]), halves = atoi(argv[5]), places = atoi(argv[8]);
    std::mt19937 random(1), other(2);
    std::uniform_real_distribution<double> some(0, 1);
    struct Shown { int64_t at, wanted; };
    std::deque<Shown> shown;
    Pacer pacer;
    long long last = 0;
    std::vector<long long> shown_at;
    double free_at = 0;
    double wait = 0, beat = 1e9 + first, length = Pacer::BEAT;
    const int PICTURES = 14400 / halves;
    for (int i = 0; i < PICTURES; i++, beat += halves * length / 2) {
        const double now = std::fmax(beat, free_at) + some(random) * 0.5e6 + (late && i % late == late - 1 ? 6e6 : 0);
        int64_t wanted = 0;
        if (atoi(argv[7])) {
            if (i % 32 == 0)
                pacer.refresh(refresh * (1 + (some(other) - 0.5) * 0.015));
            while (!shown.empty() && (double)shown.front().at < now) {      // told a little later
                if ((double)shown.front().at < now - 2 * refresh)
                    pacer.shown(shown.front().at, shown.front().wanted), shown.pop_front();
                else
                    break;
            }
            wanted = pacer.next((int64_t)now, halves);
            if (i % 32 == 0 && pacer.beat())
                length = pacer.beat();
        }
        // Android takes what is ready some time before the refresh, and not before the time that was asked for.
        const double ready = now + work + some(random) * 1.5e6;
        long long at = (long long)std::ceil((ready > (double)wanted ? ready : (double)wanted) / refresh);
        at = at > last ? at : last + 1;
        shown.push_back({(int64_t)((double)at * refresh + (some(random) - 0.5) * 0.2e6), wanted});
        if (i)
            printf("%lld ", at - last);
        wait += (double)at * refresh - beat;
        // The next picture needs a place: one is free when the picture after the one in it has come on the screen.
        if ((int)shown_at.size() >= places - 2)
            free_at = (double)shown_at[shown_at.size() - (size_t)(places - 2)] * refresh;
        shown_at.push_back(at);
        if (atoi(argv[7]))
            pacer.handed(std::fmax(free_at - now, 0));
        last = at;
    }
    printf("\n%.2f\n", wait / PICTURES / 1e6);
}
