// Which refresh of the screen a picture is for, and how long the game's beat is to be. A screen of 120 Hz shows a picture at the first refresh
// after it is ready, and when the game's beat falls close to a refresh, that is now one and now the next: 60 pictures a second, but not evenly.
// So each picture is given a refresh, always as many after the last one's as its beat is after that one's. And no screen has just the rate it
// is named by (120.44 Hz on the S20+): the beat is made a whole number of its refreshes, or one picture in every two seconds would stay longer.
// No system calls here: tests/pace_run.cpp plays the screen.
#pragma once
#include <cmath>
#include <cstdint>

class Pacer {
public:
    static constexpr double BEAT = 1e9 / 60;

    // The time from refresh to refresh as Android tells it, in ns. It wavers from call to call: good to know the screen's mode by, no more.
    void refresh(double length)
    {
        if (told && std::fabs(length / told - 1) < 0.03)
            return;
        told = R = length;
        const double n = std::round(BEAT / length);
        per_beat = n >= 2 && std::fabs(n * length / BEAT - 1) < 0.02 ? (int)n : 0;       // at 60 Hz the pictures queue up evenly by themselves
        known = started = false, heard = 0;
    }

    // An earlier picture came on the screen at that time; `wanted` is what next() said about it, or 0.
    void shown(int64_t at, int64_t wanted)
    {
        if (!per_beat)
            return;
        if (!known) {
            zero = (double)at, zero_number = 0, known = true;
            return;
        }
        // The refresh `zero_number` was at `zero`: both move on with each picture, so a small error of R never adds up.
        const double n = std::round(((double)at - zero) / R), off = (double)at - zero - n * R;
        if (n <= 0)
            return;
        zero += n * R + off * 0.05;
        zero_number += (int64_t)n;
        const double nominal = BEAT / per_beat;
        R = std::fmin(std::fmax(R + off * 0.0006 / n, nominal * (1 - MOST_OFF)), nominal * (1 + MOST_OFF));
        heard++;
        if (!started || !wanted)
            return;
        late += (double)at > (double)wanted + R;        // by a refresh or more
        if (++seen == WINDOW) {
            if (late > WINDOW / 60 && lead < longest)      // now and then one is, but these are too close to the edge
                lead += 0.5, started = false;
            seen = late = 0;
        }
    }

    // How long handing over the picture took. The screen's queue has only so many places: when it is full the game is made to wait there,
    // and pictures that are asked for so far ahead only make it wait.
    void handed(double ns)
    {
        blocked += ns > R * 0.25;
        if (++given < WINDOW)
            return;
        if (blocked > WINDOW / 10 && lead > SHORTEST)
            lead -= 0.5, longest = lead, started = false;
        given = blocked = 0;
    }

    // How long the game's beat is to be, in ns; 0: as it is
    double beat() const { return per_beat && heard >= WINDOW ? per_beat * R : 0; }

    // The time to ask for, for a picture that is ready now and `halves` halves of a beat after the last one; 0: none
    int64_t next(int64_t now, int halves)
    {
        if (!known || !per_beat)
            return 0;
        const double soonest = (double)zero_number + ((double)now - zero) / R + lead;
        number += (all_halves + halves) * per_beat / 2 - all_halves * per_beat / 2;      // three to a beat: one and two by turns
        all_halves += halves;
        const double spare = (double)number - soonest;  // 0 to 1 at the start, less for one that was drawn too long
        if (!started || halves < 0 || halves > 120 || std::fabs(spare) > 4) {
            number = (int64_t)std::ceil(soonest);
            started = true;
            clear();
        } else {
            least = std::fmin(least, spare), most = std::fmax(most, spare);
            if (++count == WINDOW) {                    // the beat and the screen have drifted apart: one step, and then none for long
                number += most < -0.2 ? 1 : least > 1.2 ? -1 : 0;
                clear();
            }
        }
        return (int64_t)(zero + ((double)(number - zero_number) - 0.5) * R);
    }

    // After a stay in the background
    void restart() { told = 0, per_beat = 0, known = started = false, lead = LEAST, longest = MOST, seen = late = heard = given = blocked = all_halves = 0; }

private:
    static constexpr int WINDOW = 120;
    static constexpr double LEAST = 2, MOST = 3, SHORTEST = 1;      // refreshes from the end of the drawing to the screen
    static constexpr double MOST_OFF = 0.01;            // how far the beat may be moved from 60 Hz
    void clear() { count = 0, least = 1e9, most = -1e9; }

    double told = 0, R = 1, zero = 0, lead = LEAST, longest = MOST, least = 1e9, most = -1e9;
    int per_beat = 0, count = 0, seen = 0, late = 0, heard = 0, given = 0, blocked = 0;
    int64_t all_halves = 0, number = 0, zero_number = 0;
    bool known = false, started = false;
};
