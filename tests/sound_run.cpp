// sound_queue.h against a phone played here: it takes 20 ms at a time. sound_run SECONDS STALL EVERY: the program stands still for STALL ms every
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
    double waiting = 0, game = 0, sum = 0;
    int parts = 0, jump = 0, before = 0;
    long long silent = 0, sample = 0;
    for (int ms = 0; ms < seconds * 1000; ms++) {
        const bool stands = stall && (every ? ms % every >= every - stall : ms >= 2000 && ms < 2000 + stall);
        while (!stands && game <= ms) {         // all that is due, at once
            int16_t pairs[735 * 2];
            for (int i = 0; i < 735; i++, sample++)
                pairs[i * 2] = pairs[i * 2 + 1] = (int16_t)std::lround(1000 * std::sin((double)sample * 0.05));
            queue.next((int)waiting, pairs, 735);
            for (size_t i = 0; i < queue.out.size(); i += 2) {
                if (!(i == 0 && waiting <= 0) && !(waiting <= 0 && i <= SoundQueue::WANTED * 2))
                    jump = std::max(jump, std::abs(queue.out[i] - before));
                before = queue.out[i];
            }
            waiting += (double)queue.out.size() / 2;
            game += 735.0 / 44.1;
        }
        if (ms % 20 == 0) {
            const double taken = 882 * queue.speed;
            if (waiting < taken && ms > 1000)
                silent += (long long)((taken - waiting) / 44.1);
            waiting = std::max(waiting - taken, 0.0);
        }
        sum += waiting / 44.1, parts++;
        if (parts == 500)
            printf("%.0f ", sum / parts), sum = parts = 0;
    }
    printf("\n%lld %d\n", silent, jump);
}
