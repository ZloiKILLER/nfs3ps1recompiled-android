package dev.nfs3ps1.port;

import android.content.Context;
import android.content.Intent;

import java.util.Arrays;
import java.util.Locale;

/**
 * MIUI and HyperOS keep what they take for a game at 60 Hz and pass over what its window and surface ask for: their service PowerKeeper decides.
 * It listens to a broadcast in which a game's rate is named; the application names its own. Xiaomi has not documented it. Where the service does
 * not know it, nothing happens.
 */
final class XiaomiScreen
{
    private static final String SERVICE = "com.miui.powerkeeper", ACTION = "com.xiaomi.joyose.OVERRIDE_GAME_FRESHRATE";

    /** ms; the service forgets when it is started anew. */
    static final int AGAIN = 20_000;

    private XiaomiScreen() {}

    static boolean made(String manufacturer, String brand)
    {
        for (String name : new String[] {manufacturer, brand})
            if (name != null && Arrays.asList("xiaomi", "redmi", "poco", "blackshark").contains(name.toLowerCase(Locale.ROOT)))
                return true;
        return false;
    }

    /** What it is asked for, 0 for nothing: 60 Hz a game has anyway. */
    static int rate(boolean made, float wanted) { return made && wanted > 61 ? Math.round(wanted) : 0; }

    /** null, or why the system did not let it through. */
    static String ask(Context context, int rate)
    {
        try
        {
            context.sendBroadcast(new Intent(ACTION).setPackage(SERVICE)
                .putExtra("override_pkg_name", context.getPackageName()).putExtra("override_freshrate", rate));
            return null;
        }
        catch (RuntimeException refused)
        {
            return refused.toString();
        }
    }
}
