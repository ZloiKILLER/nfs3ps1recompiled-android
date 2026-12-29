// pace.h against a screen played here. pace_run HERTZ PART WORK LATE HALVES DRIFT PACED PLACES:
//   HERTZ the screen, PART where in a refresh the first beat falls (0 to 1), WORK ms from the show to a picture that can be taken,
//   LATE every so many pictures one is drawn 6 ms too long (0: none), HALVES of a beat for each picture (1: 120 a second, 0: one for each refresh), DRIFT: the screen's refresh is so many millionths
//   longer than its name says, PACED 0 or 1, PLACES in the screen's queue:
//   with all of them taken the game waits. The period that Android tells wavers by 1.5 percent, more than on the S20+.
// Prints how many refreshes each picture stayed, and the mean time from its beat to the screen in ms.
// pace_run keep HERTZ SECONDS MS [SECONDS MS]...: Keeping, with pictures that take so many ms for so many seconds. Prints every() of each second.
// pace_run again HERTZ EVERY WORK LATE DRIFT PLACES TOLD WAITS: Rhythm, a picture for every EVERYth refresh; each is WORK ms at being drawn, every LATEth 9 ms more,
// and with LATE below 0 only five in a row are, by 25 ms, near the beginning. TOLD 0: Android says nothing of when pictures came. WAITS: with all places taken it
// is the swap that waits (0) or the drawing (1). Prints how many refreshes each stayed, and on the second line by how many refreshes it came
// after the time it was drawn for.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <vector>

#include "pace.h"

static int keep(int argc, char **argv)
{
    const double hertz = atof(argv[2]);
    std::mt19937 random(1);
    std::uniform_real_distribution<double> some(-0.5, 0.5);
    Keeping keeping;
    double now = 0, turn = 0, until = 0, told = 0;          // seconds; turn: when the last one was
    for (int part = 3; part + 1 < argc; part += 2)
        for (until += atof(argv[part]); now < until;) {
            const double done = now + (atof(argv[part + 1]) + some(random)) / 1000, length = keeping.every() / hertz;
            unsigned went = 0;
            for (; turn + length <= done || !went; went++)          // the turns that have gone by, or the wait for the next one
                turn += length;
            now = std::fmax(done, turn);
            keeping.picture(went, hertz);
            for (; told < now; told++)
                printf("%u ", keeping.every());
        }
    return 0;
}

static int again(char **argv)
{
    const double refresh = 1e9 / atof(argv[2]) * (1 + atof(argv[6]) / 1e6), work = atof(argv[4]) * 1e6;
    const unsigned every = (unsigned)atoi(argv[3]);
    const int late = atoi(argv[5]), places = atoi(argv[7]);
    const bool draws_wait = atoi(argv[9]);
    std::mt19937 random(1), other(2);
    std::uniform_real_distribution<double> some(0, 1);
    struct Shown { int64_t at, wanted; };
    std::deque<Shown> shown;
    std::vector<long long> shown_at;
    const auto room = [&](double now) {         // the queue may be full
        return (int)shown_at.size() >= places - 2 ? std::fmax(now, (double)shown_at[shown_at.size() - (size_t)(places - 2)] * refresh) : now;
    };
    std::vector<double> off;
    Rhythm rhythm;
    Keeping keeping;
    double now = 1e9;
    long long last = 0;
    for (int i = 0; i < 9000; i++) {
        if (i % 32 == 0)
            rhythm.refresh(refresh * (1 + (some(other) - 0.5) * 0.015));
        while (atoi(argv[8]) && !shown.empty() && (double)shown.front().at < now - 2 * refresh)
            rhythm.shown(shown.front().at, shown.front().wanted), shown.pop_front();
        const Rhythm::Turn turn = rhythm.next((int64_t)now, every * keeping.every());
        keeping.picture(turn.went, atof(argv[2]) / every);
        now = std::fmax(now, (double)turn.start) + some(random) * 0.3e6;
        if (draws_wait) {
            const double begun = now;
            now = room(now);
            rhythm.waited(now - begun);
        }
        const double ready = now + work + some(random) * 1e6 + (late > 0 && i % late == late - 1 ? 9e6 : late < 0 && i / 5 == 200 ? 25e6 : 0);
        long long at = (long long)std::ceil(std::fmax(ready, (double)turn.wanted) / refresh);
        at = at > last ? at : last + 1;
        shown.push_back({(int64_t)((double)at * refresh + (some(random) - 0.5) * 0.2e6), turn.wanted});
        off.push_back(((double)at * refresh - turn.time) / refresh);
        if (i)
            printf("%lld ", at - last);
        last = at;
        shown_at.push_back(at);
        const double drawn = now + work / 2;            // half of the work is the graphics chip's
        now = draws_wait ? drawn : room(drawn);
        rhythm.handed(now - drawn);
    }
    printf("\n");
    for (double o : off)
        printf("%.2f ", o);
    printf("\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 10 && !strcmp(argv[1], "again"))
        return again(argv);
    if (argc > 4 && !strcmp(argv[1], "keep"))
        return keep(argc, argv);
    if (argc != 9)
        return 2;
    const double refresh = 1e9 / atof(argv[1]) * (1 + atof(argv[6]) / 1e6), first = atof(argv[2]) * refresh, work = atof(argv[3]) * 1e6;
    const int late = atoi(argv[4]), places = atoi(argv[8]);
    const double halves = atof(argv[5]) > 0 ? atof(argv[5]) : 2 / Pacer::in_a_beat(refresh);
    std::mt19937 random(1), other(2);
    std::uniform_real_distribution<double> some(0, 1);
    struct Shown { int64_t at, wanted; };
    std::deque<Shown> shown;
    Pacer pacer;
    long long last = 0;
    std::vector<long long> shown_at;
    double free_at = 0;
    double wait = 0, beat = 1e9 + first, length = Pacer::BEAT;
    const int PICTURES = (int)(14400 / halves);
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
