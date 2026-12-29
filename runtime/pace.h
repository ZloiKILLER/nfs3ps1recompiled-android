// Which refresh of the screen a picture is for, and how long the game's beat is to be. A screen of 120 Hz shows a picture at the first refresh
// after it is ready, and when the game's beat falls close to a refresh, that is now one and now the next: 60 pictures a second, but not evenly.
// So each picture is given a refresh, always as many after the last one's as its beat is after that one's. And no screen has just the rate it
// is named by (120.44 Hz on the S20+): the beat is made as many of its refreshes as the name says, or one picture in every two seconds would stay
// longer. At 90 or 144 Hz that is no whole number: 60 pictures a second stay for one and two refreshes there, or two and three, in turns that are
// always the same. A picture for each refresh is even on any screen.
// No system calls here: tests/pace_run.cpp plays the screen.
#pragma once
#include <cmath>
#include <cstdint>
#include <initializer_list>

// When the refreshes of the screen are, by what Android tells of the pictures that have come on it.
class Refreshes {
public:
    static constexpr double BEAT = 1e9 / 60;

    // How many refreshes a beat has, by the rate the screen is named by; 0: it is none of these
    static double in_a_beat(double length)
    {
        for (const int hertz : {60, 72, 75, 80, 90, 96, 100, 120, 144, 165, 180, 200, 240})
            if (std::fabs(length * hertz / 1e9 - 1) < 0.02)
                return hertz / 60.0;
        return 0;
    }

protected:
    static constexpr double MOST_OFF = 0.01;            // how far from the named rate one may be

    // The time from refresh to refresh as Android tells it, in ns. It wavers from call to call: good to know the screen's mode by, no more.
    // True: it is another than before.
    bool another(double length)
    {
        if (told && std::fabs(length / told - 1) < 0.03)
            return false;
        told = R = length;
        per_beat = in_a_beat(length);
        known = false, heard = 0;
        return true;
    }
    // A picture came on the screen at that time. False: nothing can be said by it yet.
    bool one_at(int64_t at)
    {
        if (!known) {
            zero = (double)at, zero_number = 0, known = true;
            return false;
        }
        // The refresh `zero_number` was at `zero`: both move on with each picture, so a small error of R never adds up.
        const double n = std::round(((double)at - zero) / R), off = (double)at - zero - n * R;
        if (n <= 0)
            return false;
        zero += n * R + off * 0.05;
        zero_number += (int64_t)n;
        const double nominal = per_beat ? BEAT / per_beat : told;
        R = std::fmin(std::fmax(R + off * 0.0006 / n, nominal * (1 - MOST_OFF)), nominal * (1 + MOST_OFF));
        heard++;
        return true;
    }

    double told = 0, R = 1, zero = 0, per_beat = 0;
    int64_t zero_number = 0;
    int heard = 0;
    bool known = false;
};

class Pacer : public Refreshes {
public:
    void refresh(double length)
    {
        if (another(length))
            lead = std::fmax(LEAST * per_beat / 2, SHORTEST), longest = lead + 1, started = false;
    }

    // An earlier picture came on the screen at that time; `wanted` is what next() said about it, or 0.
    void shown(int64_t at, int64_t wanted)
    {
        if (!per_beat || !one_at(at) || !started || !wanted)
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
    int64_t next(int64_t now, double halves)
    {
        if (!known || !per_beat)
            return 0;
        const double soonest = (double)zero_number + ((double)now - zero) / R + lead;
        all_halves += halves;
        const double whole = std::floor(all_halves * per_beat / 2 + 0.01);      // three to a beat: one and two by turns
        number += (int64_t)(whole - before);
        before = whole;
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
        // At 60 Hz pictures queue up evenly by themselves, once the beat is the screen's, and are seen sooner.
        return per_beat > 1 ? (int64_t)(zero + ((double)(number - zero_number) - 0.5) * R) : 0;
    }

    // After a stay in the background
    void restart() { told = 0, per_beat = 0, known = started = false, seen = late = heard = given = blocked = 0, all_halves = before = 0; }

private:
    static constexpr int WINDOW = 120;
    static constexpr double LEAST = 2, SHORTEST = 1;    // refreshes from the end of the drawing to the screen: LEAST at 120 Hz, and for others as long
    void clear() { count = 0, least = 1e9, most = -1e9; }

    double lead = LEAST, longest = LEAST + 1, least = 1e9, most = -1e9;
    double all_halves = 0, before = 0;
    int count = 0, seen = 0, late = 0, given = 0, blocked = 0;
    int64_t number = 0;
    bool started = false;
};

// The same for pictures that are drawn for a refresh, and not for a beat (redraw.h): what is on them is where it is at that time. So the refresh has
// to be known before the drawing, and the thread that draws has nothing else to go by.
class Rhythm : public Refreshes {
public:
    struct Turn {
        double time;            // of the refresh, ns
        int64_t wanted;         // the time to ask for; 0: none
        int64_t start;          // before that there is no room for another picture
        unsigned went;          // turns since the last one, 1 if none was left out; 0: it begins anew
    };
    void refresh(double length)
    {
        if (another(length))
            lead = first = std::fmax(AHEAD / R, SHORTEST), longest = lead + 2, started = false;
    }
    void shown(int64_t at, int64_t wanted)
    {
        const bool was = known;
        if (told <= 0)
            return;
        const bool counts = one_at(at);
        if (!was)
            started = false;                    // from now on by the screen's own count
        if (!counts || !started || !wanted)
            return;
        late += (double)at > (double)wanted + R;
        if (++seen == WINDOW) {
            if (late > WINDOW / 40) {
                if (lead < longest)
                    lead += 0.5;
                if (tried)                      // it was needed
                    patience = patience * 2 < MOST_PATIENCE ? patience * 2 : MOST_PATIENCE;
                tried = false, calm = 0;
            }
            seen = late = 0;
        }
    }
    // Something that took long has made the lead longer, and it is over: then pictures only stand in the screen's queue and are seen later. It shows
    // by the drawing having to wait for room in most of them, ns for this one. The lead is taken back bit by bit, not below what it began with, and
    // more and more seldom if that makes pictures late.
    void waited(double ns)
    {
        held += ns > R * 0.15, roomless = ns;
        if (++heard_of < WINDOW)
            return;
        calm = held > WINDOW / 2 ? calm + 1 : 0;
        held = heard_of = 0;
        if (tried && ++since >= PROVED)
            tried = false, patience = LEAST_PATIENCE;
        if (calm < patience || lead <= first)
            return;
        lead = std::fmax(lead - 0.5, first), calm = since = 0, tried = true;
    }
    double ahead() const { return lead; }       // in refreshes, for the log
    // How long handing over the picture took: with too many ahead in the screen's queue it is the drawing that waits.
    void handed(double ns)
    {
        blocked += ns > R * 0.5;
        if (++given < WINDOW)
            return;
        if (blocked > WINDOW / 4 && lead > SHORTEST)
            lead -= 0.5, longest = std::fmax(longest - 0.5, lead);
        given = blocked = 0;
    }
    // The next picture, for the refresh that is `every` after the last one's or, if there is no time for it, so many more
    Turn next(int64_t now, unsigned every)
    {
        if (told <= 0)
            refresh(BEAT);
        const double at = known ? (double)zero_number + ((double)now - zero) / R : (double)now / R;
        unsigned went = 1;
        number += every;
        if (!started || (double)number > at + lead + every + 2 || (double)number < at - 60) {
            number = (int64_t)std::ceil(at + lead);
            started = true, went = 0;
        }
        for (; (double)number < at + lead - std::fmin(1, lead / 2); went += went != 0)
            number += every;
        // A turn is left out though the last picture took no longer than it may, but for the wait for room, and they do not come late: the screen's queue
        // has room for fewer pictures than the lead asks for. With such a lead there would be a picture at every second refresh for good (Keeping).
        // Where Android does not say when they came, nothing would tell that the shorter lead is too short.
        crowded += went > 1 && roomless > R * 0.15 && (double)now - begun - roomless < every * R * 0.9;
        if (++turns == WINDOW) {
            if (known && crowded > WINDOW / 20 && late <= WINDOW / 40 && lead > SHORTEST)
                lead = std::fmax(lead - 0.5, SHORTEST), first = std::fmin(first, lead), longest = std::fmax(longest - 0.5, lead);
            turns = crowded = 0;
        }
        const double wait = std::fmax((double)number - lead - at, 0), till = ((double)number - at) * R;
        begun = (double)now + wait * R, roomless = 0;
        return {(double)now + till, known ? now + (int64_t)(till - 0.5 * R) : 0, now + (int64_t)(wait * R), went};
    }
    void restart() { *this = Rhythm(); }

private:
    static constexpr int WINDOW = 120;
    static constexpr double AHEAD = 25e6, SHORTEST = 1.5;       // from the beginning of the drawing to the screen: ns, and refreshes
    static constexpr int LEAST_PATIENCE = 3, MOST_PATIENCE = 96, PROVED = 20;     // times WINDOW pictures
    double lead = 3, first = 3, longest = 5;
    double begun = 0, roomless = 0;             // of the last picture: when its drawing began, and how long that had to wait for room
    int seen = 0, late = 0, given = 0, blocked = 0, turns = 0, crowded = 0;
    int heard_of = 0, held = 0, calm = 0, since = 0, patience = LEAST_PATIENCE;
    bool tried = false;                         // the lead has just been taken back
    int64_t number = 0;
    bool started = false;
};

// For a picture at each refresh: a phone that cannot keep up shows one at every second refresh, or third. That is slower, but even.
class Keeping {
public:
    // A picture is done, `went` turns after the last one; one turn is every() refreshes. hertz: the screen's
    void picture(unsigned went, double hertz)
    {
        if (!went || went > 60)             // the first of a race, or after a stop
            return;
        turns += went, lost += went - 1;
        const double second = hertz / each;
        if (turns < second)
            return;
        const bool bad = lost * 20 > turns;
        turns = lost = 0;
        if (settling) {                     // a race begins with some that take long, and so does a new rate
            settling--;
            return;
        }
        since++;
        if (bad && hertz / (each + 1) >= LEAST) {
            if (tried)
                patience = std::fmin(patience * 2, LONGEST);
            tried = false, each++, since = 0, settling = 1;
        } else if (each > 1 && !tried && since >= patience) {
            tried = true, each--, since = 0, settling = 1;      // perhaps it was something that is over
        } else if (tried && since >= 10) {
            tried = false, patience = SHORTEST;
        }
    }
    unsigned every() const { return each; }
    void restart() { *this = Keeping(); }

private:
    static constexpr double LEAST = 40, SHORTEST = 15, LONGEST = 240;       // pictures a second; seconds till it tries the faster one again
    unsigned each = 1, turns = 0, lost = 0, settling = 2;
    double since = 0, patience = SHORTEST;
    bool tried = false;
};
