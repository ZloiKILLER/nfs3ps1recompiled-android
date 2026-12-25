package dev.nfs3ps1.port;

/** Which refresh rate of the screen goes with the chosen rate of pictures. */
final class ScreenRate
{
    private ScreenRate() {}

    /** Whether that many Hz show so many pictures a second evenly: each for as many refreshes. */
    static boolean fits(int rate, float hertz)
    {
        int refreshes = Math.round(hertz / rate);
        return refreshes > 0 && Math.abs(hertz / (refreshes * rate) - 1) < 0.02f;
    }

    /** Whether the screen should be asked for another rate than it has now. 30 and 60 pictures are even on most screens as they are. */
    static boolean asked(int rate, float now)
    {
        return rate == GamePreferences.RATE_MAX || rate == 120 || !fits(rate, now);
    }

    /** Whether `hertz` is better than the best one so far, 0 if there is none. */
    static boolean better(int rate, float hertz, float best)
    {
        if (best == 0 || rate == GamePreferences.RATE_MAX)
            return hertz > best;
        if (fits(rate, hertz) != fits(rate, best))
            return fits(rate, hertz);
        // a multiple: the lowest will do and saves the battery; and if none fits, the fastest
        return fits(rate, hertz) ? hertz < best : hertz > best;
    }
}
