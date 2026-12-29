// sound_queue.h against a phone played here: it takes 20 ms at a time, and as with SDL the last 7 pairs stay in the queue. The game gives its
// sound as spu.cpp does, 512 pairs and then the rest of a picture's. sound_run SECONDS STALL EVERY: the program stands still for STALL ms every
// so many ms (0: once, after two seconds), and the game then catches up. Prints for each half second the mean of what waits in ms, and at the
// end how many ms of silence were heard after the first second and the greatest jump between two samples of what was handed over (a wave of 1000).
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "sound_queue.h"

int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;
    const int seconds = atoi(argv[1]), stall = atoi(argv[2]), every = atoi(argv[3]);
    SoundQueue queue;
    constexpr int KEPT = 7;
    double waiting = 0, game = 0, sum = 0;
    int parts = 0, jump = 0, before = 0;
    long long silent = 0, sample = 0;
    bool rest = false;
    for (int ms = 0; ms < seconds * 1000; ms++) {
        const bool stands = stall && (every ? ms % every >= every - stall : ms >= 2000 && ms < 2000 + stall);
        while (!stands && game <= ms) {         // all that is due, at once
            const int count = rest ? 735 - 512 : 512;
            int16_t pairs[512 * 2];
            for (int i = 0; i < count; i++, sample++)
                pairs[i * 2] = pairs[i * 2 + 1] = (int16_t)std::lround(1000 * std::sin((double)sample * 0.05));
            queue.next((int)waiting, pairs, count);
            for (size_t i = 0; i < queue.out.size(); i += 2) {
                if (!(waiting <= KEPT && i <= SoundQueue::WANTED * 2))
                    jump = std::max(jump, std::abs(queue.out[i] - before));
                before = queue.out[i];
            }
            waiting += (double)queue.out.size() / 2;
            game += count / 44.1;
            rest = !rest;
        }
        if (ms % 20 == 0) {
            const double taken = 882 * queue.speed, there = std::max(waiting - KEPT, 0.0);
            if (there < taken && ms > 1000)
                silent += (long long)((taken - there) / 44.1);
            waiting -= std::min(taken, there);
        }
        sum += waiting / 44.1, parts++;
        if (parts == 500)
            printf("%.0f ", sum / parts), sum = parts = 0;
    }
    printf("\n%lld %d\n", silent, jump);
}
