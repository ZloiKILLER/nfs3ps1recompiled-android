package dev.nfs3ps1.port;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

/** The launcher's settings. The launcher writes them at once; the game's process reads them when it starts, and writes those of the buttons on
 * the screen. */
final class GamePreferences
{
    /** The name of the image to play, if the player has chosen it (GameImage). */
    static final String IMAGE = "image";
    /** With an image's name after it: what the player calls it. */
    static final String IMAGE_TITLE = "image_title:";
    /** Pixels of the picture for one of the PS1's, each way: 1 to MAX_SCALE, or what suits the device (Device.scale). */
    static final String SCALE = "scale";
    static final int SCALE_AUTO = 0;
    /** Polygons with exact points, which neither jump nor bend (gpu_exact in runtime/gpu.h). */
    static final String STEADY = "steady_polygons";
    /** The picture's shape: one of the three. */
    static final String FORMAT = "format";
    static final int FORMAT_4_3 = 0, FORMAT_WIDE = 1, FORMAT_STRETCHED = 2;
    /** Cars and the track always in their most detailed form; on unless switched off. */
    static final String DETAIL = "full_detail";
    /** The track drawn so many times as far as on the PS1: one of the three. */
    static final String DISTANCE = "distance";
    static final int[] DISTANCES = {1, 2, 4};

    /** Pictures a second in a race: one of these. RATE_MAX is as many as the screen shows. */
    static final String RATE = "picture_rate";
    static final int RATE_MAX = 0;
    static final int[] RATES = {30, 60, 120, RATE_MAX};
    /** Which OpenGL ES the picture is drawn with, 3 or 2: runtime/gpu_gles.cpp or gpu_gles2.cpp. */
    static final String GLES = "gles";
    /** The movies are shown, unless switched off. The switch says it the other way round. */
    static final String MOVIES = "movies";
    static final String FULL_COLOUR = "full_colour";
    static final String SOFT_TEXTURES = "soft_textures";     // in a race only with STEADY
    static final String SOFT_EDGES = "soft_edges";
    /** GpuExtras in runtime/gpu.h; all on unless switched off. Its soft_holes comes with STEADY. */
    static final String SHARP = "sharp_gauges", SOFT_LIGHTS = "soft_lights", HAZE = "haze";
    /** The picture as an old television shows it; off unless switched on. */
    static final String TELEVISION = "television";

    /** What is covered up is not drawn (Depth in runtime/gles_fast.h), the picture is the same; on unless switched off. */
    static final String SKIP_HIDDEN = "skip_hidden";

    /** The number of pictures a second over the game (runtime/fps.h); off unless switched on. */
    static final String SHOW_FPS = "show_fps";

    /** The game writes all it does to game.log, not only what went wrong (runtime/journal.h). */
    static final String DEBUG = "debug_mode";

    /** The launcher asks GitHub for a newer version when it starts, on unless switched off; the version the player does not want (AppUpdater). */
    static final String UPDATE_CHECK = "update_check", UPDATE_SKIPPED = "update_skipped";

    /** One of Language.ALL; not there: the system's. */
    static final String LANGUAGE = "language";

    /** The buttons on the screen: there at all, percent of their size and opacity, places (TouchLayout). */
    static final String TOUCH = "touch", TOUCH_SIZE = "touch_size", TOUCH_OPACITY = "touch_opacity", TOUCH_LAYOUT = "touch_layout",
        TOUCH_LAYOUT_MENU = "touch_layout_menu";
    static final int TOUCH_SIZE_LEAST = 70, TOUCH_SIZE_MOST = 130;
    static final int TOUCH_OPACITY_LEAST = 10, TOUCH_OPACITY_MOST = 100, TOUCH_OPACITY_USUAL = 50;

    /** As in runtime/gpu_gles.cpp. */
    static final int MAX_SCALE = 6;

    private GamePreferences() {}

    /** Each call looks whether the other process has written meanwhile: this one would undo that with its next change. */
    @SuppressWarnings("deprecation")
    static SharedPreferences get(Context context)
    {
        return context.getSharedPreferences("game", Context.MODE_MULTI_PROCESS);
    }

    /** Before anything else is written. A new installation begins with a good picture. Whoever has played before keeps what he had: he too may have
     * no settings yet, but he has updated the application, and there is an image, a memory card or a log. */
    static void begin(Context context)
    {
        SharedPreferences preferences = get(context);
        File folder = context.getExternalFilesDir(null);
        String[] files = folder == null ? null : folder.list();
        if (!preferences.getAll().isEmpty())
            return;
        boolean fresh = files != null && files.length == 0;
        try
        {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            fresh |= info.firstInstallTime == info.lastUpdateTime;
        }
        catch (PackageManager.NameNotFoundException e)
        {
            // this app is always there
        }
        if (files == null && !fresh)
            return;                 // the folder is not to be had now, and what the player had cannot be told
        preferences.edit().putInt(SCALE, fresh ? SCALE_AUTO : 1).putBoolean(STEADY, fresh).commit();
    }

    static int distance(SharedPreferences preferences)
    {
        // version 0.01 had a switch for twice
        int distance = preferences.getInt(DISTANCE, preferences.getBoolean("far_view", true) ? 2 : 1);
        return distance == 1 || distance == 4 ? distance : 2;
    }

    static int scale(SharedPreferences preferences)
    {
        return Math.max(SCALE_AUTO, Math.min(MAX_SCALE, preferences.getInt(SCALE, 1)));
    }

    /** What the game is started with; suits: Device.scale. Widescreen squeezes the instruments: with 240 lines whole strokes of their small letters
     * are lost, so that is never chosen for the player. Whoever chooses it himself gets it: a slow device may need it. */
    static int scale(int chosen, int format, int suits)
    {
        return chosen != SCALE_AUTO ? chosen : Math.max(format == FORMAT_WIDE ? 2 : 1, suits);
    }

    static int format(SharedPreferences preferences)
    {
        // version 0.01 had a switch for the stretched one
        int before = preferences.getBoolean("stretch", false) ? FORMAT_STRETCHED : FORMAT_4_3;
        return Math.max(FORMAT_4_3, Math.min(FORMAT_STRETCHED, preferences.getInt(FORMAT, before)));
    }

    static int rate(SharedPreferences preferences)
    {
        // version 0.01 had a switch between the first two
        int rate = preferences.getInt(RATE, preferences.getBoolean("half_rate", false) ? 30 : 60);
        return rate == 30 || rate == 120 || rate == RATE_MAX ? rate : 60;
    }

    static int gles(SharedPreferences preferences)
    {
        return preferences.getInt(GLES, 2) == 3 ? 3 : 2;     // 2 is the faster one
    }

    static int touchSize(SharedPreferences preferences)
    {
        return Math.max(TOUCH_SIZE_LEAST, Math.min(TOUCH_SIZE_MOST, preferences.getInt(TOUCH_SIZE, 100)));
    }

    static int touchOpacity(SharedPreferences preferences)
    {
        return Math.max(TOUCH_OPACITY_LEAST, Math.min(TOUCH_OPACITY_MOST, preferences.getInt(TOUCH_OPACITY, TOUCH_OPACITY_USUAL)));
    }

    /** The settings as the game's command line (main in runtime/android_main.cpp). */
    static String[] arguments(Context context)
    {
        SharedPreferences preferences = get(context);
        List<String> list = new ArrayList<>();
        GameImage image = GameImage.find(context);
        if (image.file != null)
        {
            list.add("--image");
            list.add(image.file.getPath());
        }
        for (int slot = 0; slot < GamepadSlots.COUNT; ++slot)
        {
            String pad = GamepadSlots.assigned(preferences, slot);
            if (pad.isEmpty())
                continue;
            list.add("--pad" + (slot + 1));
            list.add(pad);
        }
        list.add("--scale");
        int scale = scale(preferences);
        list.add(Integer.toString(scale(scale, format(preferences), scale == SCALE_AUTO ? Device.scale(context) : 0)));
        if (preferences.getBoolean(STEADY, false))
        {
            list.add("--exact");
            list.add("--soft-holes");       // fences and trees
        }
        if (preferences.getBoolean(DETAIL, true))
            list.add("--detail");
        list.add("--far");
        list.add(Integer.toString(distance(preferences)));
        list.add("--rate");
        list.add(Integer.toString(rate(preferences)));
        if (gles(preferences) == 2)
            list.add("--gles2");
        if (preferences.getBoolean(FULL_COLOUR, true))
            list.add("--full-colour");
        if (preferences.getBoolean(SOFT_TEXTURES, true))
            list.add("--soft-textures");
        if (preferences.getBoolean(SOFT_EDGES, true))
            list.add("--soft-edges");
        if (preferences.getBoolean(SHARP, true))
            list.add("--sharp-gauges");
        if (preferences.getBoolean(SOFT_LIGHTS, true))
            list.add("--soft-lights");
        if (preferences.getBoolean(HAZE, true))
            list.add("--haze");
        if (preferences.getBoolean(TELEVISION, false))
            list.add("--television");
        if (!preferences.getBoolean(MOVIES, true))
            list.add("--no-movies");
        int format = format(preferences);
        if (format != FORMAT_4_3)
            list.add(format == FORMAT_WIDE ? "--wide" : "--stretch");
        if (!preferences.getBoolean(SKIP_HIDDEN, true))
            list.add("--draw-hidden");
        if (preferences.getBoolean(SHOW_FPS, false))
            list.add("--show-fps");
        if (preferences.getBoolean(DEBUG, false))
            list.add("--debug");
        return list.toArray(new String[0]);
    }
}
