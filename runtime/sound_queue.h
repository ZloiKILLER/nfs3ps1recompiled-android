#pragma once
// What of the game's sound goes to the phone, and when. The game plays by its own clock and the phone by the one of its sound chip, and they do
// not quite agree. So some of it waits in between, and the speed follows how much that is, by half a percent at the most.
// When the program has stood still, the game catches up, and its sound comes all at once. What then waits is heard later by as much, and at half
// a percent that would last most of a minute: a horn long after its button. So what has not been needed for two or three seconds is left out.
// No system calls here: tests/sound_run.cpp plays the phone.
#include <algorithm>
#include <cstdint>
#include <vector>

class SoundQueue {
public:
    static constexpr int RATE = 44100, WANTED = RATE * 60 / 1000, NEEDED = RATE * 35 / 1000, MOST = WANTED * 4;      // pairs of samples
    std::vector<int16_t> out;                   // what is to be handed over now
    double speed = 1;                           // how fast to play it

    // So many still wait, and these are the game's next.
    void next(int waiting, const int16_t *samples, int count)
    {
        out.clear();
        if (waiting <= DRY) {                   // it begins with a silence, also after a standstill
            out.assign(WANTED * 2, 0);
            average = WANTED;
            leave = 0, tail.clear();
            begin();
        } else {
            average += ((float)waiting - average) * 0.02f;
            low = std::min(low, waiting);
            if (waiting > MOST)
                leave = std::max(leave, waiting - WANTED);
            else if ((since += count) >= RATE) {
                const int least = std::min(low, low_before);
                if (least > WANTED && !leave) {
                    leave = least - NEEDED;
                    begin();
                }
                low_before = low, low = MOST * 2, since = 0;
            }
        }
        const int left = std::min(leave, count);
        if (left && tail.empty())
            tail.assign(samples, samples + std::min(left, FADE) * 2), faded = 0;
        leave -= left;
        average -= (float)left;
        average = std::max(average, 0.0f);
        const size_t from = out.size();
        out.insert(out.end(), samples + left * 2, samples + count * 2);
        if (left < count && !tail.empty()) {    // what would have come goes over into what comes
            const int all = (int)tail.size() / 2, n = std::min(all - faded, count - left);      // the rest of it with the next ones: a short one clicks
            for (int i = 0; i < n * 2; i++)
                out[from + (size_t)i] = (int16_t)((tail[(size_t)(faded * 2 + i)] * (all - faded - i / 2) + out[from + (size_t)i] * (faded + i / 2)) / all);
            if ((faded += n) == all)
                tail.clear();
        }
        speed = 1 + std::min(std::max((average - WANTED) / WANTED * 0.01f, -0.005f), 0.005f);
    }

private:
    static constexpr int FADE = 256, DRY = 16;  // so many are nothing: SDL keeps the last 7 back, which its filter needs beside what is yet to come
    void begin() { low = MOST * 2, low_before = 0, since = 0; }
    float average = WANTED;
    int low = MOST * 2, low_before = 0;         // the least that has waited in this second and in the one before
    int since = 0;                              // how much of the sound this second has had
    int leave = 0;                              // so many are still to be left out
    std::vector<int16_t> tail;                  // the first of those
    int faded = 0;                              // so many of them have gone over already
};
